// Окно VOT. Здесь только Win32: элементы управления, их связь с командами партии и показ её событий.
// Партия работает в своих потоках и сообщает о себе сообщениями WM_APP, поэтому окно отвечает во время перевода.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>

#include <objidl.h>
// Заголовки GDI+ рассчитывают на макросы min и max, которые отключает NOMINMAX.
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>
#include <uxtheme.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <thread>

#include "../jobs/batch.hpp"
#include "../accounts/batch_gateway.hpp"
#include "../provider/dubbing.hpp"
#include "../i18n/catalog.hpp"
#include "../jobs/settings.hpp"
#include "../updates/updates.hpp"
#include "ui.hpp"

using namespace vot;

namespace {

constexpr UINT WM_APP_EVENT = WM_APP + 1;
constexpr UINT WM_APP_ACCOUNT = WM_APP + 2;
constexpr UINT WM_APP_UPDATE = WM_APP + 4;  // проверка обновлений завершилась
constexpr UINT_PTR kMaintainTimer = 1;
constexpr UINT_PTR kTrafficTimer = 2;
constexpr UINT_PTR kUpdateTimer = 3;
constexpr wchar_t kWindowClass[] = L"VotMainWindow";

enum Id : int {
  kSource = 100, kPickFile, kPickFolder, kOutput, kPickOutput, kLanguage, kVoice, kJobs, kLimit, kAccount,
  kConnection, kNote, kStart, kPause, kResume, kStop, kStatus, kProgress, kList,
  kLogin, kCheckAccount, kRemoveAccount, kAccountStatus, kOwnClient, kTraffic,
  kTheme, kFallback, kDetails, kLog, kOpenResult, kRevealResult, kUiLanguage, kSettings, kClearLog
};

std::wstring wide(std::string_view text) {
  if (text.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
  std::wstring out(size_t(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), size);
  return out;
}

std::string utf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
  std::string out(size_t(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), size, nullptr, nullptr);
  return out;
}

struct UiEvent {
  enum Kind { planned, item_started, item_note, item_finished, state, finished, login_required, account_switched } kind;
  size_t index = 0;
  std::string text;
  jobs::Plan plan;
  jobs::ItemResult item;
  int count = 0;
  jobs::BatchState batch_state = jobs::BatchState::preparing;
  jobs::Summary summary;
};

// Переносит события партии из рабочих потоков в очередь сообщений окна.
class WindowObserver : public jobs::BatchObserver {
 public:
  HWND window = nullptr;
  void planned(const jobs::Plan& plan) override {
    auto event = std::make_unique<UiEvent>();
    event->kind = UiEvent::planned;
    event->plan = plan;
    post(std::move(event));
  }
  void item_started(size_t index) override { post(UiEvent::item_started, index, {}); }
  void item_note(size_t index, const std::string& message) override { post(UiEvent::item_note, index, message); }
  void item_finished(size_t index, const jobs::ItemResult& item, int finished) override {
    auto event = std::make_unique<UiEvent>();
    event->kind = UiEvent::item_finished;
    event->index = index;
    event->item = item;
    event->count = finished;
    post(std::move(event));
  }
  void state_changed(jobs::BatchState state) override {
    auto event = std::make_unique<UiEvent>();
    event->kind = UiEvent::state;
    event->batch_state = state;
    post(std::move(event));
  }
  void login_required(const std::string& account) override { post(UiEvent::login_required, 0, account); }
  // Запасной аккаунт: text — «прежний ID, перевод строки, новый ID».
  void account_switched(const std::string& from, const std::string& to) { post(UiEvent::account_switched, 0, from + "\n" + to); }
  void finished(const jobs::Summary& summary) override {
    auto event = std::make_unique<UiEvent>();
    event->kind = UiEvent::finished;
    event->summary = summary;
    post(std::move(event));
  }

 private:
  void post(UiEvent::Kind kind, size_t index, std::string text) {
    auto event = std::make_unique<UiEvent>();
    event->kind = kind;
    event->index = index;
    event->text = std::move(text);
    post(std::move(event));
  }
  void post(std::unique_ptr<UiEvent> event) {
    if (PostMessageW(window, WM_APP_EVENT, 0, reinterpret_cast<LPARAM>(event.get()))) event.release();
  }
};

// Транспорт, маршрут которого меняется на ходу: аккаунты держат на него одну ссылку.
class SwitchTransport : public network::Transport {
 public:
  void use(std::shared_ptr<network::Transport> next) {
    std::lock_guard lock(mutex_);
    current_ = std::move(next);
  }
  network::Response send(const network::Request& request, CancelToken* cancel) override {
    std::shared_ptr<network::Transport> current;
    {
      std::lock_guard lock(mutex_);
      current = current_;
    }
    return current->send(request, cancel);
  }

 private:
  std::mutex mutex_;
  std::shared_ptr<network::Transport> current_;
};

// Выбранный маршрут настроить не удалось. Запросы не уходят напрямую по ошибке, а отклоняются с причиной.
class BrokenTransport : public network::Transport {
 public:
  explicit BrokenTransport(std::string reason) : reason_(std::move(reason)) {}
  network::Response send(const network::Request&, CancelToken*) override { throw network::NetworkError(reason_); }

 private:
  std::string reason_;
};

// Итог сетевой операции с аккаунтами, выполненной вне потока окна.
struct AccountDone {
  std::string error;
  std::function<void()> then;  // выполняется в потоке окна
};

// Строка очереди со всем, что о ней известно: по ней рисуется раздел «Подробности».
// Состояние файла в очереди. Текст для показа даёт row_state_name, перевод — tr.
enum class RowState { queued, working, done, verified, error, stopped, skipped };
const wchar_t* row_state_name(RowState state) {
  static const wchar_t* names[] = {L"В очереди", L"Обработка", L"Готово", L"Проверено", L"Ошибка", L"Остановлено", L"Не начат"};
  return names[int(state)];
}

struct Row {
  std::wstring name, now, error;
  RowState state = RowState::queued;
  int percent = 0;
  ULONGLONG started = 0, finished = 0;  // GetTickCount64
  std::vector<std::pair<std::wstring, std::wstring>> log;  // время и событие
  fs::path output;
  std::wstring key;  // полный путь исходника: по нему история обработки видео хранится между запусками
};

struct App {
  HWND window = nullptr;
  std::vector<Row> rows;
  // История обработки каждого видео: события всех запусков, пока её не очистят. Хранится в state\history.json.
  std::map<std::wstring, std::vector<std::pair<std::wstring, std::wstring>>> history;
  bool details = false;    // раздел «Подробности» показан: партия запускалась хотя бы раз
  bool follow = true;      // выделение само переходит к файлу в работе, пока пользователь не выбрал строку
  bool selecting = false;  // выделение меняет программа, а не пользователь
  int shown = -1;          // строка, показанная в «Подробностях»
  ULONGLONG batch_started = 0;
  int finished = 0;
  fs::path batch_output;
  ITaskbarList3* taskbar = nullptr;
  std::vector<int> placement;  // положение окна для настроек
  results::Layout layout;
  std::unique_ptr<jobs::Journal> journal;
  WindowObserver observer;
  std::unique_ptr<provider::Dubbing> dubbing;  // перевод дорожек для идущей партии
  std::unique_ptr<jobs::Batch> batch;
  jobs::BatchState state = jobs::BatchState::finished;  // finished — партии нет
  bool close_after_stop = false;
  int total = 0;

  SwitchTransport transport;
  accounts::SystemClock clock;
  std::unique_ptr<accounts::Accounts> accounts;
  std::unique_ptr<accounts::BatchGateway> gateway;
  std::vector<accounts::Account> account_list;
  std::thread account_thread;  // одна сетевая операция с аккаунтами одновременно
  bool account_busy = false;
  CancelToken account_cancel;
  std::string batch_account;    // аккаунт, закреплённый за идущей партией
  std::string waiting_account;  // аккаунт, входа в который ждёт партия
  int connection_index = 0;
  bool prompt_open = false;  // открыто окно ввода: фоновые операции с аккаунтами не начинаются

  // Проверка новой версии: отдельный сетевой клиент без прокси и без доступа Яндекса, одна проверка одновременно.
  std::unique_ptr<network::Transport> update_transport;
  std::unique_ptr<updates::Checker> checker;
  std::thread update_thread;
  bool update_busy = false;
  CancelToken update_cancel;
  HWND settings_window = nullptr;  // открытое окно настроек: ему сообщается об итоге проверки

  // Оформление: карточки на светлом фоне, акцентная главная кнопка, собственный индикатор хода.
  struct Card {
    RECT rect;
    std::wstring title;
  };
  std::vector<Card> cards;
  struct Frame {
    RECT rect;
    int id;
  };
  std::vector<Frame> frames;  // рамки полей ввода и списка
  int focused_field = 0;
  HICON icon = nullptr;
  int progress = 0;
  int header_left = 0;  // левый край элементов шапки

  i18n::Catalog catalog;            // переводы интерфейса
  std::string ui_language = "ru";   // выбранный язык интерфейса
};
App app;

// Перевод строки интерфейса на выбранный язык. Русский текст — ключ каталога (desktop/lang/ru.txt).
std::wstring tr(const wchar_t* russian) { return wide(app.catalog.translate(utf8(russian))); }
// Сообщение очереди, перевода или ошибка: приходит по-русски в UTF-8 и сверяется с шаблонами каталога.
std::wstring tr_text(const std::string& russian) { return wide(app.catalog.translate(russian)); }
// Перевод с подстановкой значений вместо {0}, {1}…
std::wstring fmt(const wchar_t* russian, std::initializer_list<std::wstring> arguments) {
  std::vector<std::string> values;
  for (const std::wstring& argument : arguments) values.push_back(utf8(argument));
  return wide(i18n::format(app.catalog.translate(utf8(russian)), values));
}

// Текст, вшитый в программу как ресурс RCDATA (файлы языков).
std::string_view resource_text(const std::wstring& name) {
  const HRSRC found = FindResourceW(nullptr, name.c_str(), RT_RCDATA);
  const HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
  const void* data = loaded ? LockResource(loaded) : nullptr;
  return data ? std::string_view(static_cast<const char*>(data), SizeofResource(nullptr, found)) : std::string_view();
}

// Выбирает язык интерфейса. Неизвестный код — русский.
void load_language(const std::string& code) {
  const i18n::LanguageInfo* info = i18n::find_language(code);
  app.ui_language = info ? info->code : "ru";
  std::wstring name = L"LANG_" + wide(app.ui_language);
  for (wchar_t& c : name) c = wchar_t(towupper(c));
  app.catalog.set_language(app.ui_language == "ru" ? std::string_view() : resource_text(name));
}

HWND control(int id) { return GetDlgItem(app.window, id); }

std::wstring text_of(int id) {
  const HWND handle = control(id);
  std::wstring text(size_t(GetWindowTextLengthW(handle)) + 1, L'\0');
  text.resize(size_t(GetWindowTextW(handle, text.data(), int(text.size()))));
  return text;
}

std::string selected_account();
void save_settings_quietly();
void show_connection_summary();
void connection_dialog(HWND owner);
void show_account_status();
void refresh_theme();
bool running();
void settings_dialog();
void start_update_check();
void show_update_notice();
void layout_controls();

std::string trimmed(std::string text) {
  const auto first = text.find_first_not_of(" \t\r\n"), last = text.find_last_not_of(" \t\r\n");
  return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
}

bool checked(int id) { return SendMessageW(control(id), BM_GETCHECK, 0, 0) == BST_CHECKED; }
void set_checked(int id, bool value) { SendMessageW(control(id), BM_SETCHECK, value ? BST_CHECKED : BST_UNCHECKED, 0); }
void set_status(const std::wstring& text) { SetWindowTextW(control(kStatus), text.c_str()); }

using ui::scale;

HWND create(const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex_style = 0) {
  return CreateWindowExW(ex_style, cls, text, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | style, 0, 0, 0, 0, app.window,
                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
}

void label(int id) { create(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE, id); }

enum LabelId : int { kLabelSource = 200, kLabelOutput, kLabelLanguage, kLabelVoice, kLabelJobs, kLabelLimit,
                     kLabelAccount, kLabelConnection };

HWND button(int id, ui::Icon icon, bool primary = false, DWORD extra = 0) {
  const HWND handle = create(L"BUTTON", L"", WS_TABSTOP | BS_OWNERDRAW | extra, id);
  ui::make_button(handle, icon, primary);
  return handle;
}
HWND check_box(int id) {
  const HWND handle = create(L"BUTTON", L"", WS_TABSTOP | BS_OWNERDRAW, id);
  ui::make_check(handle);
  return handle;
}
HWND combo(int id, bool flags = false, bool bare = false) {
  const HWND handle = create(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS, id);
  ui::make_combo(handle, flags, bare);
  return handle;
}

struct Language {
  const wchar_t* code;
  const wchar_t* name;
};
// Языки перевода: только те, на которых сервис озвучивает. Русский первый и выбран по умолчанию.
const Language kTargets[] = {{L"ru", L"Русский"}, {L"en", L"Английский"}, {L"kk", L"Казахский"}};

// Заполняет список языков названиями на языке интерфейса и выбирает code.
template <size_t N>
void fill_languages(HWND list, const Language (&languages)[N], const std::string& code) {
  SendMessageW(list, CB_RESETCONTENT, 0, 0);
  for (const Language& language : languages) {
    const LRESULT index = SendMessageW(list, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(tr(language.name).c_str()));
    SendMessageW(list, CB_SETITEMDATA, WPARAM(index), ui::language_data(language.code));
  }
  const LPARAM wanted = ui::language_data(wide(code));
  const int count = int(SendMessageW(list, CB_GETCOUNT, 0, 0));
  for (int i = 0; i < count; i++)
    if (SendMessageW(list, CB_GETITEMDATA, WPARAM(i), 0) == wanted) {
      SendMessageW(list, CB_SETCURSEL, WPARAM(i), 0);
      return;
    }
  if (wanted) {
    // Код из настроек, которого нет в списке: показываем как есть.
    const LRESULT added = SendMessageW(list, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(code).c_str()));
    SendMessageW(list, CB_SETITEMDATA, WPARAM(added), wanted);
    SendMessageW(list, CB_SETCURSEL, WPARAM(added), 0);
  } else {
    SendMessageW(list, CB_SETCURSEL, 0, 0);
  }
}
std::string language_of(HWND list) {
  const LRESULT index = SendMessageW(list, CB_GETCURSEL, 0, 0);
  return index < 0 ? std::string() : utf8(ui::language_code(SendMessageW(list, CB_GETITEMDATA, WPARAM(index), 0)));
}

// Язык перевода, выбранный в окне.
std::string chosen_target() { return language_of(control(kLanguage)); }

// Полоса хода: общая для партии и для файла в «Подробностях».
void draw_bar(HDC device, RECT area, int done, int total) {
  const ui::Palette& c = ui::state.colors;
  Gdiplus::Graphics graphics(device);
  graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  const float width = float(area.right - area.left), height = float(area.bottom - area.top);
  const Gdiplus::RectF box(float(area.left), float(area.top), width, height);
  Gdiplus::GraphicsPath track;
  ui::rounded(track, box, height / 2);
  Gdiplus::SolidBrush track_brush(c.track);
  graphics.FillPath(&track_brush, &track);
  if (total > 0 && done > 0) {
    const float filled = std::max(height, width * float(std::min(done, total)) / float(total));
    Gdiplus::GraphicsPath bar;
    ui::rounded(bar, Gdiplus::RectF(box.X, box.Y, filled, height), height / 2);
    Gdiplus::LinearGradientBrush bar_brush(Gdiplus::PointF(box.X, 0), Gdiplus::PointF(box.X + width, 0),
                                           Gdiplus::Color(255, 56, 132, 255), Gdiplus::Color(255, 112, 66, 232));
    graphics.FillPath(&bar_brush, &bar);
  }
}

void draw_progress(const DRAWITEMSTRUCT& item) {
  FillRect(item.hDC, &item.rcItem, ui::state.surface);
  draw_bar(item.hDC, item.rcItem, app.progress, app.total);
}

void set_progress(int finished) {
  app.progress = finished;
  InvalidateRect(control(kProgress), nullptr, FALSE);
}

// Цвет состояния файла: готовое зелёным, проверенное синим, ошибка красным.
COLORREF state_color(RowState value) {
  const ui::Palette& c = ui::state.colors;
  return value == RowState::done ? c.ok : value == RowState::verified ? c.info : value == RowState::error ? c.error
         : value == RowState::working ? c.active : c.muted;
}

std::wstring duration_text(ULONGLONG ms) {
  const ULONGLONG seconds = ms / 1000;
  wchar_t buffer[32];
  if (seconds >= 3600) wsprintfW(buffer, L"%d:%02d:%02d", int(seconds / 3600), int(seconds / 60 % 60), int(seconds % 60));
  else wsprintfW(buffer, L"%02d:%02d", int(seconds / 60), int(seconds % 60));
  return buffer;
}

// Фон окна: шапка со значком и карточки с мягкой тенью. Элементы управления лежат поверх карточек.
void paint_window(HDC target) {
  const ui::Palette& c = ui::state.colors;
  RECT client;
  GetClientRect(app.window, &client);
  const HDC memory = CreateCompatibleDC(target);
  const HBITMAP bitmap = CreateCompatibleBitmap(target, client.right, client.bottom);
  const HGDIOBJ old_bitmap = SelectObject(memory, bitmap);
  FillRect(memory, &client, ui::state.background);
  {
    Gdiplus::Graphics graphics(memory);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    const float radius = float(scale(10));
    for (const App::Card& card : app.cards) {
      const Gdiplus::RectF box(float(card.rect.left), float(card.rect.top), float(card.rect.right - card.rect.left),
                               float(card.rect.bottom - card.rect.top));
      for (int layer = 4; layer >= 1; layer--) {  // тень: несколько полупрозрачных слоёв со смещением вниз
        Gdiplus::RectF shadow = box;
        shadow.Inflate(float(layer), float(layer));
        shadow.Offset(0, float(scale(2)));
        Gdiplus::GraphicsPath path;
        ui::rounded(path, shadow, radius + float(layer));
        Gdiplus::SolidBrush brush(c.shadow);
        graphics.FillPath(&brush, &path);
      }
      Gdiplus::GraphicsPath path;
      ui::rounded(path, box, radius);
      Gdiplus::SolidBrush brush(ui::color(c.surface));
      graphics.FillPath(&brush, &path);
      Gdiplus::Pen pen(c.card_border, 1.0f);
      graphics.DrawPath(&pen, &path);
    }
    for (const App::Frame& frame : app.frames) {
      const bool focused = frame.id == app.focused_field;
      const bool enabled = frame.id == kList || frame.id == kLog || IsWindowEnabled(control(frame.id));
      const Gdiplus::RectF box(float(frame.rect.left) + 0.5f, float(frame.rect.top) + 0.5f,
                               float(frame.rect.right - frame.rect.left) - 1.0f, float(frame.rect.bottom - frame.rect.top) - 1.0f);
      Gdiplus::GraphicsPath path;
      ui::rounded(path, box, float(scale(6)));
      Gdiplus::SolidBrush fill(enabled ? ui::color(c.field) : c.button_off);
      graphics.FillPath(&fill, &path);
      Gdiplus::Pen pen(focused ? c.accent : c.field_border, focused ? 2.0f : 1.0f);
      graphics.DrawPath(&pen, &path);
    }
  }
  if (app.icon) DrawIconEx(memory, scale(22), scale(14), app.icon, scale(44), scale(44), 0, nullptr, DI_NORMAL);
  SetBkMode(memory, TRANSPARENT);
  const auto text = [&](const wchar_t* value, HFONT font, COLORREF color, int x, int y, int width) {
    const HGDIOBJ previous = SelectObject(memory, font);
    SetTextColor(memory, color);
    RECT box{x, y, x + width, y + scale(30)};
    DrawTextW(memory, value, -1, &box, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(memory, previous);
  };
  {
    // Название по высоте стоит посередине значка.
    const HGDIOBJ previous = SelectObject(memory, ui::state.title);
    SetTextColor(memory, c.text);
    RECT box{scale(78), scale(14), scale(78) + scale(300), scale(14) + scale(44)};
    DrawTextW(memory, L"VOT", -1, &box, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(memory, previous);
  }
  for (const App::Card& card : app.cards)
    text(card.title.c_str(), ui::state.bold, c.text, card.rect.left + scale(18), card.rect.top + scale(12), card.rect.right - card.rect.left - scale(36));
  BitBlt(target, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
  SelectObject(memory, old_bitmap);
  DeleteObject(bitmap);
  DeleteDC(memory);
}

// Цвета строк списка: состояние цветом, выбранная строка — фоном палитры.
LRESULT list_custom_draw(NMLVCUSTOMDRAW* draw) {
  const ui::Palette& c = ui::state.colors;
  if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
  if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
  if (draw->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
    const int row = int(draw->nmcd.dwItemSpec);
    const bool selected = ListView_GetItemState(draw->nmcd.hdr.hwndFrom, row, LVIS_SELECTED) != 0;
    draw->clrText = c.text;
    draw->clrTextBk = selected ? c.selection : c.field;
    if (draw->iSubItem == 1 && row >= 0 && size_t(row) < app.rows.size()) draw->clrText = state_color(app.rows[size_t(row)].state);
    if (draw->iSubItem == 2) draw->clrText = c.muted;
    // Выделение рисуется цветом палитры, а не системным.
    draw->nmcd.uItemState &= ~UINT(CDIS_SELECTED | CDIS_FOCUS);
    return CDRF_NEWFONT;
  }
  return CDRF_DODEFAULT;
}

// Раздел «Подробности»: файл, выбранный в списке.
void draw_details(const DRAWITEMSTRUCT& item) {
  const ui::Palette& c = ui::state.colors;
  const HDC device = item.hDC;
  RECT area = item.rcItem;
  FillRect(device, &area, ui::state.surface);
  SetBkMode(device, TRANSPARENT);
  const auto text = [&](const std::wstring& value, HFONT font, COLORREF color, RECT box, UINT format) {
    const HGDIOBJ previous = SelectObject(device, font);
    SetTextColor(device, color);
    DrawTextW(device, value.c_str(), -1, &box, format | DT_NOPREFIX);
    SelectObject(device, previous);
  };
  const UINT single = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS;
  const int line = ui::state.text_height + scale(6);
  int y = area.top;
  text(tr(L"Подробности"), ui::state.bold, c.text, {area.left, y, area.right, y + line}, single);
  y += line + scale(2);
  if (app.shown < 0 || size_t(app.shown) >= app.rows.size()) {
    text(tr(L"Выберите файл в списке, чтобы увидеть ход его обработки."), ui::state.font, c.muted, {area.left, y, area.right, area.bottom},
         DT_LEFT | DT_WORDBREAK);
    return;
  }
  const Row& row = app.rows[size_t(app.shown)];
  text(row.name, ui::state.font, c.text, {area.left, y, area.right, y + line}, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
  y += line;
  std::wstring state = tr(row_state_name(row.state));
  if (row.started) state += L" · " + duration_text((row.finished ? row.finished : GetTickCount64()) - row.started);
  text(state, ui::state.bold, state_color(row.state), {area.left, y, area.right - scale(52), y + line}, single);
  text(std::to_wstring(row.percent) + L" %", ui::state.font, c.muted, {area.right - scale(52), y, area.right, y + line},
       DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
  y += line + scale(2);
  draw_bar(device, {area.left, y, area.right, y + scale(8)}, row.percent, 100);
  y += scale(8) + scale(8);
  text(row.error.empty() ? row.now : row.error, ui::state.font, row.error.empty() ? c.muted : c.error,
       {area.left, y, area.right, area.bottom}, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
}

void set_row(int row, int column, const std::wstring& text);

// Подписи, подсказки и списки на выбранном языке интерфейса. Вызывается при создании окна и при смене языка.
void apply_texts() {
  const auto set = [](int id, const wchar_t* russian) { SetWindowTextW(control(id), tr(russian).c_str()); };
  const auto cue = [](int id, const wchar_t* russian) {
    SendMessageW(control(id), EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(tr(russian).c_str()));
  };
  const auto tip = [](int id, const wchar_t* russian) { ui::add_tip(app.window, control(id), tr(russian).c_str()); };
  SetWindowTextW(app.window, L"VOT");

  set(kLabelSource, L"Источник");
  set(kPickFile, L"Файл…");
  set(kPickFolder, L"Папка…");
  set(kLabelOutput, L"Результат");
  set(kPickOutput, L"Выбрать…");
  cue(kOutput, L"По умолчанию: папка внутри источника");
  cue(kSource, L"Видео или папка с видео");
  set(kLabelLanguage, L"Язык перевода");
  fill_languages(control(kLanguage), kTargets, chosen_target().empty() ? "ru" : chosen_target());
  set(kLabelVoice, L"Озвучка");
  set(kLabelJobs, L"Одновременно");
  set(kLabelLimit, L"Лимит файлов");
  cue(kLimit, L"все");

  set(kLabelAccount, L"Аккаунт");
  set(kLogin, L"Войти…");
  set(kCheckAccount, L"Проверить");
  set(kRemoveAccount, L"Удалить");
  set(kLabelConnection, L"Соединение");
  set(kOwnClient, L"Своя регистрация OAuth…");
  set(kFallback, L"Запасной аккаунт, если выбранный требует входа");

  set(kStart, L"Начать");
  set(kPause, L"Приостановить");
  set(kResume, L"Продолжить");
  set(kStop, L"Остановить");
  set(kClearLog, L"Очистить");
  set(kOpenResult, L"Открыть видео");
  set(kRevealResult, L"Показать в папке");
  const wchar_t* titles[] = {L"Файл", L"Состояние", L"Сведения"};
  for (int i = 0; i < 3; i++) {
    const std::wstring title = tr(titles[i]);
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT;
    column.pszText = const_cast<wchar_t*>(title.c_str());
    ListView_SetColumn(control(kList), i, &column);
  }
  for (size_t row = 0; row < app.rows.size(); row++) set_row(int(row), 1, tr(row_state_name(app.rows[row].state)));

  tip(kSource, L"Файл или папку с видео можно перетащить в окно.");
  tip(kLanguage, L"Язык, на котором будет озвучка. Язык исходника программа определяет сама: по метке дорожки, а дорожку без "
                 L"метки распознаёт сервис перевода.");
  tip(kJobs, L"Сколько видео и частей длинных дорожек обрабатывается одновременно.");
  tip(kFallback, L"Если посреди партии Яндекс потребует заново войти в выбранный аккаунт, перевод продолжится с другим "
                 L"действительным аккаунтом.");
  tip(kOwnClient, L"Своё приложение OAuth позволяет продлевать вход автоматически.");
  tip(kPause, L"Отправленные части завершаются. Новые файлы и части не выдаются, пока партию не продолжат.");
  tip(kStop, L"Процессы завершаются, незаконченные файлы убираются. Подтверждённые результаты остаются.");
  tip(kSettings, L"Настройки");
  tip(kClearLog, L"Стереть историю обработки этого видео.");
  tip(kUiLanguage, L"Язык приложения");
}

void create_controls() {
  const DWORD edit = WS_TABSTOP | ES_AUTOHSCROLL;
  using ui::Icon;
  // Шапка: язык приложения, настройки, тема.
  combo(kUiLanguage, true, true);
  for (const i18n::LanguageInfo& language : i18n::languages()) {
    const LRESULT index = SendMessageW(control(kUiLanguage), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(language.name).c_str()));
    SendMessageW(control(kUiLanguage), CB_SETITEMDATA, WPARAM(index), ui::language_data(wide(language.code)));
    if (app.ui_language == language.code) SendMessageW(control(kUiLanguage), CB_SETCURSEL, WPARAM(index), 0);
  }
  button(kSettings, Icon::gear, false, BS_FLAT);
  button(kTheme, Icon::moon, false, BS_FLAT);

  label(kLabelSource);
  create(L"EDIT", L"", edit, kSource);
  button(kPickFile, Icon::file);
  button(kPickFolder, Icon::folder);
  label(kLabelOutput);
  create(L"EDIT", L"", edit, kOutput);
  button(kPickOutput, Icon::folder);

  label(kLabelLanguage);
  combo(kLanguage, true);
  label(kLabelVoice);
  combo(kVoice);
  SendMessageW(control(kVoice), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Live Voice"));
  SendMessageW(control(kVoice), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Standard"));
  label(kLabelJobs);
  combo(kJobs);
  for (int i = 1; i <= 12; i++)
    SendMessageW(control(kJobs), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(std::to_wstring(i).c_str()));
  label(kLabelLimit);
  create(L"EDIT", L"", edit | ES_NUMBER, kLimit);
  SendMessageW(control(kLimit), EM_LIMITTEXT, 9, 0);

  // Аккаунт и соединение для следующей партии. Идущая партия остаётся с тем аккаунтом, с которым запущена.
  label(kLabelAccount);
  combo(kAccount);
  button(kLogin, Icon::person);
  button(kCheckAccount, Icon::refresh);
  button(kRemoveAccount, Icon::trash);
  label(kLabelConnection);
  create(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS | SS_CENTERIMAGE, kConnection);
  button(kOwnClient, Icon::key);
  check_box(kFallback);
  create(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, kAccountStatus);

  button(kStart, Icon::play, true);
  button(kPause, Icon::pause);
  button(kResume, Icon::resume);
  button(kStop, Icon::stop);
  create(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS | SS_CENTERIMAGE, kStatus);
  create(L"STATIC", L"", SS_OWNERDRAW, kProgress);
  create(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, kTraffic);
  create(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER, kList);
  ListView_SetExtendedListViewStyle(control(kList), LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
  for (int i = 0; i < 3; i++) {
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH;
    column.pszText = const_cast<wchar_t*>(L"");
    column.cx = 100;
    ListView_InsertColumn(control(kList), i, &column);
  }
  ui::make_list(control(kList));

  // «Подробности» скрыты до первого запуска партии.
  create(L"STATIC", L"", SS_OWNERDRAW, kDetails);
  create(L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, kLog);
  button(kClearLog, Icon::broom);
  button(kOpenResult, Icon::play);
  button(kRevealResult, Icon::folder);
  for (int id : {kDetails, kLog, kOpenResult, kRevealResult, kClearLog}) ShowWindow(control(id), SW_HIDE);
  apply_texts();
}

void apply_font() {
  ui::set_fonts(app.window, ui::state.dpi);
  EnumChildWindows(
      app.window,
      [](HWND child, LPARAM font) -> BOOL {
        SendMessageW(child, WM_SETFONT, WPARAM(font), TRUE);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(ui::state.font));
  SendMessageW(control(kLog), WM_SETFONT, WPARAM(ui::state.small_font), TRUE);
}

void place(int id, int x, int y, int width, int height) {
  // SWP_NOCOPYBITS: при перемещении элемент перерисовывается, а не переносит старые пиксели вместе с тем,
  // что было нарисовано поверх него в прежней раскладке.
  SetWindowPos(control(id), nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
}

// Поле ввода в скруглённой рамке: рамку рисует окно, само поле без границы стоит внутри по центру.
void place_field(int id, int x, int y, int width, int height) {
  app.frames.push_back({{x, y, x + width, y + height}, id});
  const int text_height = std::min(height - scale(4), ui::state.text_height + scale(2));
  place(id, x + scale(9), y + (height - text_height) / 2, width - scale(18), text_height);
}

void layout_controls() {
  RECT client;
  GetClientRect(app.window, &client);
  const int margin = scale(20), pad = scale(18), gap = scale(10), row = scale(30), step = scale(38), title = scale(34);
  const int label_width = scale(118), button_width = scale(104);
  app.cards.clear();
  app.frames.clear();
  // Шапка справа налево: тема, настройки, язык приложения.
  place(kTheme, client.right - margin - scale(42), scale(16), scale(42), scale(38));
  place(kSettings, client.right - margin - scale(42) * 2 - scale(8), scale(16), scale(42), scale(38));
  app.header_left = client.right - margin - scale(42) * 2 - scale(8) * 2 - scale(186);
  place(kUiLanguage, app.header_left, scale(18), scale(186), scale(460));
  ui::fit_combo(control(kUiLanguage), scale(34));
  const int top = scale(72);
  const int total_width = client.right - 2 * margin - scale(16);
  const int left_width = total_width * 58 / 100;

  // Карточка «Что переводим».
  int left = margin, right = margin + left_width;
  int x0 = left + pad, x1 = right - pad, field = x0 + label_width;
  int y = top + pad + title - scale(8);
  place(kLabelSource, x0, y, label_width, row);
  place_field(kSource, field, y, x1 - field - 2 * (button_width + gap), row);
  place(kPickFile, x1 - 2 * button_width - gap, y, button_width, row);
  place(kPickFolder, x1 - button_width, y, button_width, row);
  y += step;
  place(kLabelOutput, x0, y, label_width, row);
  place_field(kOutput, field, y, x1 - field - 2 * (button_width + gap), row);
  place(kPickOutput, x1 - 2 * button_width - gap, y, 2 * button_width + gap, row);
  y += step;
  const int half = (x1 - x0 - gap * 2) / 2;
  const auto place_combo = [&](int id, int x, int top_y, int width) {
    place(id, x, top_y, width, scale(360));
    ui::fit_combo(control(id), row);
  };
  place(kLabelLanguage, x0, y, label_width, row);
  place_combo(kLanguage, field, y, scale(176));
  place(kLabelVoice, x0 + half + gap * 2, y, scale(112), row);
  place_combo(kVoice, x0 + half + gap * 2 + scale(112), y, scale(136));
  y += step;
  place(kLabelJobs, x0, y, label_width, row);
  place_combo(kJobs, field, y, scale(80));
  place(kLabelLimit, x0 + half + gap * 2, y, scale(112), row);
  place_field(kLimit, x0 + half + gap * 2 + scale(112), y, scale(136), row);
  const int left_bottom = y + row + pad - scale(4);

  // Карточка «Аккаунт и соединение».
  const int account_left = right + scale(16), account_right = client.right - margin;
  x0 = account_left + pad;
  x1 = account_right - pad;
  const int narrow_label = scale(96);
  y = top + pad + title - scale(8);
  place(kLabelAccount, x0, y, narrow_label, row);
  place_combo(kAccount, x0 + narrow_label, y, x1 - x0 - narrow_label);
  y += step;
  const int third = (x1 - x0 - 2 * gap) / 3;
  place(kLogin, x0, y, third, row);
  place(kCheckAccount, x0 + third + gap, y, third, row);
  place(kRemoveAccount, x0 + 2 * (third + gap), y, x1 - x0 - 2 * (third + gap), row);
  y += step;
  place(kLabelConnection, x0, y, narrow_label, row);
  place(kConnection, x0 + narrow_label, y, x1 - x0 - narrow_label, row);
  y += step;
  place(kOwnClient, x0, y, std::min(x1 - x0, scale(250)), row);
  y += step - scale(2);
  place(kFallback, x0, y, x1 - x0, row);
  y += step - scale(6);
  const int status_height = 2 * ui::state.text_height + scale(6);
  const int cards_bottom = std::max(left_bottom, y + status_height + pad - scale(6));
  place(kAccountStatus, x0, y, x1 - x0, cards_bottom - pad + scale(6) - y);
  app.cards.push_back({{left, top, right, cards_bottom}, tr(L"Что переводим")});
  app.cards.push_back({{account_left, top, account_right, cards_bottom}, tr(L"Аккаунт и соединение")});

  // Карточка «Очередь» занимает остальное место: слева команды и список, справа во всю высоту «Подробности».
  left = margin;
  right = client.right - margin;
  x0 = left + pad;
  x1 = right - pad;
  const int queue_top = cards_bottom + scale(16);
  const int queue_bottom = std::max(queue_top + scale(250), int(client.bottom) - margin);
  const int traffic_height = ui::state.text_height + scale(4);
  const int content_bottom = queue_bottom - pad - traffic_height - scale(4);
  const int details_width = app.details ? std::max(scale(320), (x1 - x0) * 38 / 100) : 0;
  const int list_right = app.details ? x1 - details_width - scale(18) : x1;
  y = queue_top + pad + title - scale(8);
  int x = x0;
  for (int id : {kStart, kPause, kResume, kStop}) {
    const int width = id == kStart ? scale(122) : scale(140);
    place(id, x, y, width, scale(34));
    x += width + scale(8);
  }
  // Без «Подробностей» строка состояния помещается справа от кнопок, с ними — под кнопками.
  if (app.details) {
    y += scale(40);
    place(kStatus, x0, y, list_right - x0, ui::state.text_height + scale(6));
    y += ui::state.text_height + scale(12);
  } else {
    place(kStatus, x + gap, y, std::max(scale(50), x1 - x - gap), scale(34));
    y += scale(46);
  }
  place(kProgress, x0, y, list_right - x0, scale(8));
  y += scale(20);
  // Под карточкой списка — строка трафика и паузы сервиса.
  const int list_width = list_right - x0, list_height = std::max(scale(60), content_bottom - y);
  place(kTraffic, x0, content_bottom + scale(6), x1 - x0, traffic_height);
  app.frames.push_back({{x0, y, x0 + list_width, y + list_height}, kList});
  place(kList, x0 + scale(2), y + scale(2), list_width - scale(4), list_height - scale(4));
  const int inner = list_width - GetSystemMetrics(SM_CXVSCROLL) - scale(8);
  ListView_SetColumnWidth(control(kList), 1, scale(110));
  ListView_SetColumnWidth(control(kList), 0, (inner - scale(110)) * 45 / 100);
  ListView_SetColumnWidth(control(kList), 2, LVSCW_AUTOSIZE_USEHEADER);
  if (app.details) {
    const int dx = list_right + scale(18), details_top = queue_top + scale(10);
    const int head = 4 * (ui::state.text_height + scale(6)) + scale(22) + ui::state.text_height;
    const int buttons_y = content_bottom - scale(32);
    place(kDetails, dx, details_top, x1 - dx, head);
    const int log_top = details_top + head + scale(4);
    app.frames.push_back({{dx, log_top, x1, buttons_y - scale(8)}, kLog});
    place(kLog, dx + scale(8), log_top + scale(6), x1 - dx - scale(12), std::max(scale(20), buttons_y - scale(8) - log_top - scale(12)));
    // Слева «Очистить», правее две кнопки результата.
    const int tight = scale(6), clear_button = std::min(scale(106), (x1 - dx - 2 * tight) / 3);
    const int rx = dx + clear_button + tight, half_button = (x1 - rx - tight) * 46 / 100;
    place(kClearLog, dx, buttons_y, clear_button, scale(32));
    place(kOpenResult, rx, buttons_y, half_button, scale(32));
    place(kRevealResult, rx + half_button + tight, buttons_y, x1 - rx - half_button - tight, scale(32));
  }
  app.cards.push_back({{left, queue_top, right, queue_bottom}, tr(L"Очередь")});
  // Перерисовываются и окно, и все элементы: после перестановки на них не остаётся следов прежней раскладки.
  RedrawWindow(app.window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

// Значения элементов управления как есть; проверку выполняет jobs::validate при запуске.
jobs::Settings read_controls() {
  jobs::Settings settings = jobs::Settings::load(app.layout);  // сохраняет поля, которых в окне пока нет
  settings.input = trimmed(utf8(text_of(kSource)));
  settings.output = trimmed(utf8(text_of(kOutput)));
  settings.target = chosen_target();
  settings.ui_language = app.ui_language;
  settings.voice = SendMessageW(control(kVoice), CB_GETCURSEL, 0, 0) == 1 ? results::Voice::standard : results::Voice::live;
  settings.jobs = int(SendMessageW(control(kJobs), CB_GETCURSEL, 0, 0)) + 1;
  const std::string limit = trimmed(utf8(text_of(kLimit)));
  settings.limit = limit.empty() ? 0 : std::strtoull(limit.c_str(), nullptr, 10);
  settings.account = selected_account();
  settings.connection = app.connection_index == 1 ? "custom" : "direct";
  settings.fallback_account = checked(kFallback);
  settings.theme = ui::state.colors.dark ? "dark" : "light";
  if (!app.placement.empty()) settings.window = app.placement;
  return settings;
}

void show_settings(const jobs::Settings& settings) {
  SetWindowTextW(control(kSource), wide(settings.input).c_str());
  SetWindowTextW(control(kOutput), wide(settings.output).c_str());
  // Язык перевода при каждом открытии окна — русский: случайно оставленный другой язык не уйдёт в партию.
  fill_languages(control(kLanguage), kTargets, "ru");
  SendMessageW(control(kVoice), CB_SETCURSEL, settings.voice == results::Voice::standard ? 1 : 0, 0);
  SendMessageW(control(kJobs), CB_SETCURSEL, WPARAM(settings.jobs - 1), 0);
  SetWindowTextW(control(kLimit), settings.limit ? std::to_wstring(settings.limit).c_str() : L"");
  set_checked(kFallback, settings.fallback_account);
}

void save_settings_quietly() {
  try {
    jobs::Settings settings = read_controls();
    // Недопустимые значения не сохраняются поверх прежних.
    const jobs::Settings saved = jobs::Settings::load(app.layout);
    if (settings.jobs < 1 || settings.jobs > 12) settings.jobs = saved.jobs;
    if (!media::find_target(settings.target)) settings.target = saved.target;
    settings.save(app.layout);
  } catch (const std::exception&) {
    // Настройки — удобство; окно закрывается и без них.
  }
}

bool running() { return app.batch != nullptr; }
void update_account_controls();

void update_commands() {
  using jobs::BatchState;
  const bool active = running();
  const BatchState state = app.state;
  EnableWindow(control(kStart), !active);
  EnableWindow(control(kPause), active && (state == BatchState::running || state == BatchState::waiting_login));
  EnableWindow(control(kResume), active && state == BatchState::paused);
  EnableWindow(control(kStop), active && state != BatchState::stopping && state != BatchState::finished);
  // Параметры партии закреплены за ней на время работы. Журнал переключается сразу.
  for (int id : {kSource, kPickFile, kPickFolder, kOutput, kPickOutput, kLanguage, kVoice, kJobs, kLimit})
    EnableWindow(control(id), !active);
  update_account_controls();
  InvalidateRect(app.window, nullptr, FALSE);  // рамки полей повторяют их доступность
}

void set_row(int row, int column, const std::wstring& text) {
  ListView_SetItemText(control(kList), row, column, const_cast<wchar_t*>(text.c_str()));
}

// Мегабайты с одним знаком после запятой; единицу измерения добавляет строка каталога.
std::wstring megabytes(uint64_t bytes) {
  const uint64_t tenths = bytes * 10 / 1048576;
  return std::to_wstring(tenths / 10) + L"," + std::to_wstring(tenths % 10);
}

// Строка под списком: куда и сколько данных ушло за партию и ждёт ли очередь паузу Яндекса.
void show_traffic() {
  if (!app.dubbing) return;
  const provider::Traffic traffic = app.dubbing->traffic();
  std::wstring text =
      fmt(L"Трафик партии: служебные запросы — {0} ({1} КБ) · отдано через Cloudflare — {2} МБ · скачано озвучки — {3} МБ",
          {std::to_wstring(traffic.control_calls), std::to_wstring((traffic.control_sent + traffic.control_received + 1023) / 1024),
           megabytes(traffic.served), megabytes(traffic.downloaded)});
  if (const int64_t until = app.dubbing->paused_until_ms()) {
    const std::time_t seconds = std::time_t(until / 1000);
    std::tm local{};
    localtime_s(&local, &seconds);
    wchar_t clock[16];
    wcsftime(clock, 16, L"%H:%M", &local);
    text = fmt(L"Яндекс ограничил частоту: очередь ждёт до {0}.", {clock}) + L"  " + text;
  }
  SetWindowTextW(control(kTraffic), text.c_str());
}

std::wstring time_now() {
  SYSTEMTIME now;
  GetLocalTime(&now);
  wchar_t buffer[32];
  wsprintfW(buffer, L"%02d.%02d %02d:%02d:%02d", int(now.wDay), int(now.wMonth), int(now.wHour), int(now.wMinute), int(now.wSecond));
  return buffer;
}

// Примерная доля работы над файлом по его последнему событию. Назад полоса не идёт.
int stage_percent(const std::wstring& note, int previous) {
  const auto has = [&](const wchar_t* part) { return note.find(part) != std::wstring::npos; };
  int value = previous;
  if (has(L"Контрольная сумма")) value = 4;
  else if (has(L"Проверка готового файла")) value = 50;
  else if (has(L"Перевод дорожки")) value = 10;
  else if (has(L"Подготовка звука")) value = 14;
  else if (has(L"из кэша")) value = 70;
  else if (has(L"Готово частей: ")) {
    const size_t at = note.find(L"Готово частей: ") + 15, of = note.find(L" из ", at);
    const int done = _wtoi(note.c_str() + at), total = of == std::wstring::npos ? 0 : _wtoi(note.c_str() + of + 4);
    if (total > 0) value = 25 + 45 * std::min(done, total) / total;
  } else if (has(L"отправлен")) value = 22;
  else if (has(L"Яндекс обрабатывает")) value = 35;
  else if (has(L"Склейка частей")) value = 72;
  else if (has(L"Сборка видео")) value = 80;
  else if (has(L"Проверка результата")) value = 92;
  return std::max(previous, value);
}

// История обработки видео переживает перезапуск программы. У одного видео хранится не больше 400 последних
// событий, всего — не больше 500 видео.
void load_history() {
  const auto saved = try_read_json(app.layout.state() / "history.json");
  if (!saved || !saved->is_object()) return;
  for (const auto& [file, events] : saved->items()) {
    if (!events.is_array()) continue;
    auto& log = app.history[wide(file)];
    for (const Json& event : events)
      if (event.is_array() && event.size() == 2 && event[0].is_string() && event[1].is_string())
        log.emplace_back(wide(event[0].get<std::string>()), wide(event[1].get<std::string>()));
  }
}

void save_history() {
  try {
    // Лишние видео отбрасываются начиная с тех, которых нет в текущей очереди.
    std::set<std::wstring> current;
    for (const Row& row : app.rows) current.insert(row.key);
    for (auto it = app.history.begin(); it != app.history.end() && app.history.size() > 500;)
      it = current.count(it->first) ? std::next(it) : app.history.erase(it);
    Json value = Json::object();
    for (auto& [file, log] : app.history) {
      if (log.empty()) continue;
      if (log.size() > 400) log.erase(log.begin(), log.end() - 400);
      Json events = Json::array();
      for (const auto& [time, event] : log) events.push_back(Json::array({utf8(time), utf8(event)}));
      value[utf8(file)] = std::move(events);
    }
    fs::create_directories(app.layout.state());
    write_json_atomic(app.layout.state() / "history.json", value);
  } catch (const std::exception&) {
    // История — удобство: работа от неё не зависит.
  }
}

// Показывает в «Подробностях» строку списка: историю обработки этого видео и кнопки результата.
void show_row(int row) {
  app.shown = row >= 0 && size_t(row) < app.rows.size() ? row : -1;
  std::wstring text;
  bool has_result = false;
  if (app.shown >= 0) {
    const Row& shown = app.rows[size_t(app.shown)];
    for (const auto& [time, event] : shown.log) text += time + L"  " + event + L"\r\n";
    std::error_code error;
    has_result = !shown.output.empty() && (shown.state == RowState::done || shown.state == RowState::verified) &&
                 fs::exists(shown.output, error);
  }
  SetWindowTextW(control(kLog), text.c_str());
  SendMessageW(control(kLog), EM_SETSEL, WPARAM(text.size()), LPARAM(text.size()));
  SendMessageW(control(kLog), EM_SCROLLCARET, 0, 0);
  EnableWindow(control(kOpenResult), has_result);
  EnableWindow(control(kRevealResult), has_result);
  EnableWindow(control(kClearLog), !text.empty());
  InvalidateRect(control(kDetails), nullptr, FALSE);
}

// «Очистить»: история показанного видео стирается и в окне, и на диске. Состояние файла в очереди остаётся.
void clear_shown_history() {
  if (app.shown < 0 || size_t(app.shown) >= app.rows.size()) return;
  Row& row = app.rows[size_t(app.shown)];
  row.log.clear();
  app.history.erase(row.key);
  save_history();
  show_row(app.shown);
}

void select_row(int row) {
  app.selecting = true;
  ListView_SetItemState(control(kList), row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
  app.selecting = false;
  if (app.shown != row) show_row(row);
}

void add_log(size_t index, const std::wstring& text) {
  if (index >= app.rows.size()) return;
  Row& row = app.rows[index];
  row.log.emplace_back(time_now(), text);
  app.history[row.key].push_back(row.log.back());
  if (int(index) == app.shown) {
    EnableWindow(control(kClearLog), TRUE);
    const std::wstring line = row.log.back().first + L"  " + text + L"\r\n";
    const int end = GetWindowTextLengthW(control(kLog));
    SendMessageW(control(kLog), EM_SETSEL, WPARAM(end), LPARAM(end));
    SendMessageW(control(kLog), EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
    InvalidateRect(control(kDetails), nullptr, FALSE);
  }
}

// Открывает готовое видео выбранной строки или показывает его в Проводнике.
void open_result(bool reveal) {
  if (app.shown < 0 || size_t(app.shown) >= app.rows.size()) return;
  const fs::path& file = app.rows[size_t(app.shown)].output;
  std::error_code error;
  if (file.empty() || !fs::exists(file, error)) return;
  if (reveal) {
    const std::wstring arguments = L"/select,\"" + file.wstring() + L"\"";
    ShellExecuteW(app.window, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
  } else {
    ShellExecuteW(app.window, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  }
}

void copy_text(HWND owner, const std::wstring& text) {
  if (!OpenClipboard(owner)) return;
  EmptyClipboard();
  if (const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
    std::memcpy(GlobalLock(memory), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
  }
  CloseClipboard();
}

// Ход партии на кнопке программы в панели задач.
void show_taskbar(TBPFLAG flag) {
  if (!app.taskbar) return;
  app.taskbar->SetProgressState(app.window, flag);
  if (flag != TBPF_NOPROGRESS && app.total > 0)
    app.taskbar->SetProgressValue(app.window, ULONGLONG(std::max(app.finished, 0)) * 100 + 2, ULONGLONG(app.total) * 100);
}

// Строка состояния во время работы: сколько файлов готово и сколько прошло времени.
void show_running_status() {
  if (!app.batch || app.state != jobs::BatchState::running || !app.total) return;
  set_status(fmt(L"Обработано {0} из {1}. Прошло {2}.", {std::to_wstring(app.finished), std::to_wstring(app.total),
                                                         duration_text(GetTickCount64() - app.batch_started)}));
}

void start_batch() {
  jobs::Settings settings = read_controls();
  // Язык исходника определяется для каждой дорожки при разборе файла: по её метке, а дорожку без метки
  // распознаёт сервис перевода. Дорожки, которые уже звучат на языке перевода, не переводятся.
  try {
    jobs::validate(settings.request());
    settings.save(app.layout);
  } catch (const std::exception& failure) {
    MessageBoxW(app.window, tr_text(failure.what()).c_str(), L"VOT", MB_OK | MB_ICONWARNING);
    return;
  }
  app.journal->set_directory(settings.journal_directory(app.layout));
  app.journal->set_enabled(settings.journal);
  ListView_DeleteAllItems(control(kList));
  app.rows.clear();
  app.follow = true;
  app.finished = 0;
  app.batch_started = GetTickCount64();
  if (!app.details) {
    // «Подробности» появляются с первым запуском и остаются, чтобы можно было посмотреть итог.
    app.details = true;
    for (int id : {kDetails, kLog, kOpenResult, kRevealResult, kClearLog}) ShowWindow(control(id), SW_SHOW);
    layout_controls();
  }
  show_row(-1);
  set_progress(0);
  app.total = 0;
  app.state = jobs::BatchState::preparing;
  set_status(tr(L"Подготовка: поиск видео и проверка папки результата…"));
  jobs::BatchRequest request = settings.request();
  // Аккаунт закрепляется за партией при запуске; Standard и проверка готовых файлов входа не требуют.
  if (settings.voice != results::Voice::live) request.account.clear();
  app.batch_account = request.account;
  app.waiting_account.clear();
  app.gateway->allow_fallback(settings.fallback_account,
                              [](const std::string& from, const std::string& to) { app.observer.account_switched(from, to); });
  // Движок перевода лежит рядом с программой. Без него собираются только файлы, которым перевод не нужен.
  app.dubbing.reset();
  try {
    provider::DubbingOptions options;
    options.layout = app.layout;
    options.engine_module = platform::executable_dir() / platform::library_name("vot-engine");
    options.cloudflared = app.layout.bin / platform::tool_name("cloudflared");
    options.jobs = request.jobs;
    options.audio_cache = settings.audio_cache;
    options.cache_root = settings.cache_directory(app.layout);
    app.dubbing = std::make_unique<provider::Dubbing>(options, app.transport);
    const provider::EngineInfo engine = app.dubbing->engine();
    SetWindowTextW(control(kTraffic),
                   fmt(L"Движок перевода {0}, протокол SDK {1}.", {wide(engine.engine_version), wide(engine.sdk_version)}).c_str());
  } catch (const std::exception& failure) {
    SetWindowTextW(control(kTraffic), fmt(L"Движок перевода не загружен: {0}", {tr_text(failure.what())}).c_str());
  }
  SetTimer(app.window, kTrafficTimer, 1000, nullptr);
  app.batch = std::make_unique<jobs::Batch>(app.layout, request, app.observer, app.journal.get(), app.dubbing.get(),
                                            app.gateway.get());
  update_commands();
  show_taskbar(TBPF_INDETERMINATE);
  app.batch->start();
}

void set_row_state(size_t index, RowState state) {
  if (index >= app.rows.size()) return;
  app.rows[index].state = state;
  set_row(int(index), 1, tr(row_state_name(state)));
}

void on_event(const UiEvent& event) {
  using jobs::BatchState;
  switch (event.kind) {
    case UiEvent::planned: {
      app.total = int(event.plan.files.size());
      app.batch_output = event.plan.output;
      set_progress(0);
      SendMessageW(control(kList), WM_SETREDRAW, FALSE, 0);
      for (size_t i = 0; i < event.plan.files.size(); i++) {
        Row row;
        row.name = wide(event.plan.files[i]);
        // История прошлых запусков этого видео показывается вместе с новой.
        row.key = wide(platform::lower(to_utf8(event.plan.root / from_utf8(event.plan.files[i]))));
        if (const auto known = app.history.find(row.key); known != app.history.end()) row.log = known->second;
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = int(i);
        item.pszText = const_cast<wchar_t*>(row.name.c_str());
        ListView_InsertItem(control(kList), &item);
        set_row(int(i), 1, tr(row_state_name(RowState::queued)));
        app.rows.push_back(std::move(row));
      }
      SendMessageW(control(kList), WM_SETREDRAW, TRUE, 0);
      ListView_SetColumnWidth(control(kList), 2, LVSCW_AUTOSIZE_USEHEADER);
      set_status(fmt(L"Результат: {0}", {event.plan.output.wstring()}));
      show_taskbar(TBPF_NORMAL);
      break;
    }
    case UiEvent::item_started:
      if (event.index < app.rows.size()) {
        app.rows[event.index].started = GetTickCount64();
        set_row_state(event.index, RowState::working);
        add_log(event.index, tr(L"Начало обработки"));
        ListView_EnsureVisible(control(kList), int(event.index), FALSE);
        // Выделение следует за работой, пока пользователь сам не выбрал строку.
        const bool idle = app.shown < 0 || app.rows[size_t(app.shown)].finished || !app.rows[size_t(app.shown)].started;
        if (app.follow && idle) select_row(int(event.index));
      }
      break;
    case UiEvent::item_note:
      set_row(int(event.index), 2, tr_text(event.text));
      if (event.index < app.rows.size()) {
        Row& row = app.rows[event.index];
        row.now = tr_text(event.text);
        row.percent = stage_percent(wide(event.text), row.percent);  // доля считается по исходному тексту события
        add_log(event.index, row.now);
        if (int(event.index) == app.shown) InvalidateRect(control(kDetails), nullptr, FALSE);
      }
      break;
    case UiEvent::item_finished: {
      const std::string& status = event.item.status;
      const std::wstring note = status == "error" ? tr_text(event.item.error)
                                : status == "done" ? tr(L"Видео собрано, проверено и опубликовано")
                                : status == "verified" ? tr(L"Готовый файл подтверждён квитанцией и проверкой потоков")
                                                       : tr(L"Файл не опубликован");
      set_row_state(event.index, status == "done" ? RowState::done : status == "verified" ? RowState::verified
                                 : status == "stopped" ? RowState::stopped : RowState::error);
      set_row(int(event.index), 2, note);
      if (event.index < app.rows.size()) {
        Row& row = app.rows[event.index];
        row.finished = GetTickCount64();
        if (!row.started) row.started = row.finished;
        row.now = note;
        row.output = event.item.output;
        if (status == "error") row.error = note;
        if (status == "done" || status == "verified") row.percent = 100;
        add_log(event.index, note);
        if (int(event.index) == app.shown) {
          show_row(app.shown);
          // Файл закончен: показываем следующий, который ещё в работе.
          if (app.follow)
            for (size_t i = 0; i < app.rows.size(); i++)
              if (app.rows[i].started && !app.rows[i].finished) {
                select_row(int(i));
                break;
              }
        }
      }
      app.finished = event.count;
      set_progress(event.count);
      show_running_status();
      show_taskbar(app.state == BatchState::paused ? TBPF_PAUSED : TBPF_NORMAL);
      break;
    }
    case UiEvent::state:
      if (app.state == BatchState::stopping && event.batch_state != BatchState::finished) break;
      app.state = event.batch_state;
      if (event.batch_state == BatchState::paused)
        set_status(tr(L"Пауза: отправленные части завершаются, новые файлы и части не выдаются."));
      else if (event.batch_state == BatchState::running)
        set_status(tr(L"Обработка идёт."));
      else if (event.batch_state == BatchState::waiting_login)
        set_status(tr(L"Нужен вход в аккаунт Яндекса: нажмите «Войти…». Файлы без перевода продолжают обрабатываться."));
      else if (event.batch_state == BatchState::stopping)
        set_status(tr(L"Остановка: завершаются процессы, незаконченные файлы убираются…"));
      if (event.batch_state == BatchState::paused || event.batch_state == BatchState::waiting_login) show_taskbar(TBPF_PAUSED);
      else if (event.batch_state == BatchState::running && app.total) show_taskbar(TBPF_NORMAL);
      show_running_status();
      update_commands();
      break;
    case UiEvent::login_required:
      app.waiting_account = event.text;
      FlashWindow(app.window, TRUE);
      break;
    case UiEvent::account_switched: {
      const size_t split = event.text.find('\n');
      const auto name = [](const std::string& id) {
        for (const auto& account : app.account_list)
          if (account.id == id) return wide(account.login.empty() ? account.id : account.login);
        return wide(id);
      };
      const std::wstring note = fmt(L"Аккаунт {0} требует входа. Перевод продолжается с аккаунтом {1}.",
                                    {name(event.text.substr(0, split)),
                                     name(split == std::string::npos ? std::string() : event.text.substr(split + 1))});
      SetWindowTextW(control(kAccountStatus), note.c_str());
      for (size_t i = 0; i < app.rows.size(); i++)
        if (app.rows[i].started && !app.rows[i].finished) add_log(i, note);
      break;
    }
    case UiEvent::finished: {
      app.batch.reset();  // поток партии уже завершается; здесь он присоединяется
      save_history();
      KillTimer(app.window, kTrafficTimer);
      show_traffic();
      app.dubbing.reset();  // закрывает временную ссылку и рабочую папку партии
      app.batch_account.clear();
      app.waiting_account.clear();
      app.state = BatchState::finished;
      const jobs::Summary& s = event.summary;
      std::wstring text;
      if (!s.error.empty()) text = tr_text(s.error);
      else
        text = fmt(s.stopped ? L"Остановлено. Создано: {0}, проверено готовых: {1}, ошибок: {2}. Время: {3}."
                             : L"Партия завершена. Создано: {0}, проверено готовых: {1}, ошибок: {2}. Время: {3}.",
                   {std::to_wstring(s.done), std::to_wstring(s.verified), std::to_wstring(s.failed),
                    duration_text(GetTickCount64() - app.batch_started)});
      set_status(text);
      // Файлы, до которых очередь не дошла, не должны выглядеть ожидающими.
      for (size_t row = 0; row < app.rows.size(); row++)
        if (app.rows[row].state == RowState::queued || app.rows[row].state == RowState::working) {
          set_row_state(row, RowState::skipped);
          if (!app.rows[row].finished) app.rows[row].finished = app.rows[row].started;
        }
      show_row(app.shown);
      update_commands();
      // Итог виден и на панели задач: ошибка красным, а если окно не на виду — кнопка мигает.
      show_taskbar(s.failed || !s.error.empty() ? TBPF_ERROR : TBPF_NOPROGRESS);
      if (GetForegroundWindow() != app.window) {
        FLASHWINFO flash{sizeof flash, app.window, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
        FlashWindowEx(&flash);
      }
      if (app.close_after_stop) DestroyWindow(app.window);
      break;
    }
  }
}

// Диалог выбора файла или папки. Возвращает пустую строку при отмене.
std::wstring pick(bool folder, const std::wstring& title, HWND owner = nullptr) {
  std::wstring result;
  IFileOpenDialog* dialog = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return result;
  DWORD options = 0;
  dialog->GetOptions(&options);
  dialog->SetOptions(options | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
  dialog->SetTitle(title.c_str());
  if (!folder) {
    const std::wstring video_name = tr(L"Видео"), all_name = tr(L"Все файлы");
    const COMDLG_FILTERSPEC filters[] = {
        {video_name.c_str(), L"*.mp4;*.m4v;*.mkv;*.mov;*.webm;*.avi;*.wmv;*.flv;*.ts;*.m2ts;*.mts;*.mpg;*.mpeg;*.ogv;*.3gp;*.vob;*.asf;*.mxf;*.f4v"},
        {all_name.c_str(), L"*.*"}};
    dialog->SetFileTypes(2, filters);
  }
  if (SUCCEEDED(dialog->Show(owner ? owner : app.window))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        result = path;
        CoTaskMemFree(path);
      }
      item->Release();
    }
  }
  dialog->Release();
  return result;
}

// ---- Аккаунты и соединение ----

std::string selected_account() {
  const LRESULT index = SendMessageW(control(kAccount), CB_GETCURSEL, 0, 0);
  return index >= 0 && size_t(index) < app.account_list.size() ? app.account_list[size_t(index)].id : std::string();
}

void show_account_status() {
  std::wstring text = tr(L"Аккаунтов нет. Для Live Voice нажмите «Войти…» и добавьте аккаунт Яндекса.");
  const std::string id = selected_account();
  for (const auto& account : app.account_list)
    if (account.id == id) text = fmt(L"Вход: {0}.", {tr_text(accounts::describe_state(account, app.clock.now()))});
  if (!app.accounts->own_client_id().empty()) text += L" " + tr(L"Своя регистрация OAuth включена.");
  SetWindowTextW(control(kAccountStatus), text.c_str());
}

void update_account_controls() {
  const bool free = !app.account_busy;
  const bool chosen = !selected_account().empty();
  EnableWindow(control(kLogin), free);
  EnableWindow(control(kCheckAccount), free && chosen);
  EnableWindow(control(kRemoveAccount), free && chosen);
  EnableWindow(control(kOwnClient), free);
  EnableWindow(control(kAccount), !app.account_list.empty());
}

// Перечитывает аккаунты с диска. select — какой аккаунт выбрать; по умолчанию выбор сохраняется.
void refresh_accounts(const std::string& select = {}) {
  const std::string keep = !select.empty() ? select : selected_account();
  app.account_list = app.accounts->list();
  SendMessageW(control(kAccount), CB_RESETCONTENT, 0, 0);
  int chosen = app.account_list.empty() ? -1 : 0;
  for (size_t i = 0; i < app.account_list.size(); i++) {
    const auto& account = app.account_list[i];
    SendMessageW(control(kAccount), CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(wide(account.login.empty() ? account.id : account.login).c_str()));
    if (account.id == keep) chosen = int(i);
  }
  SendMessageW(control(kAccount), CB_SETCURSEL, WPARAM(chosen), 0);
  show_account_status();
  update_account_controls();
}

// Выполняет сетевую операцию вне потока окна. work возвращает продолжение для потока окна.
void run_account_task(const std::wstring& status, std::function<std::function<void()>()> work) {
  if (app.account_busy) return;
  if (app.account_thread.joinable()) app.account_thread.join();
  app.account_busy = true;
  update_account_controls();
  if (!status.empty()) SetWindowTextW(control(kAccountStatus), status.c_str());
  app.account_thread = std::thread([work = std::move(work), window = app.window] {
    auto done = std::make_unique<AccountDone>();
    try {
      done->then = work();
    } catch (const Cancelled&) {
    } catch (const std::exception& failure) {
      done->error = mask_secrets(failure.what());
    }
    if (PostMessageW(window, WM_APP_ACCOUNT, 0, reinterpret_cast<LPARAM>(done.get()))) done.release();
  });
}

// Назначает маршрут служебных запросов. Бросает Error, если выбранный прокси не настроен.
void apply_connection(const std::string& connection) {
  std::string proxy;
  if (connection == "custom") {
    proxy = platform::unprotect(read_text(app.layout.state() / "proxy.secret"));
  }
  proxy = network::normalize_proxy(proxy);
  if (connection != "direct" && proxy.empty()) throw Error("Адрес SOCKS5 не задан.");
  app.transport.use(network::make_transport(proxy));
}

// Общая для окон ввода отрисовка: фон и рамки полей, кнопки и цвета темы. true — сообщение обработано.
bool dialog_message(HWND window, UINT message, WPARAM wparam, LPARAM lparam, LRESULT& result, int muted_id = 0) {
  switch (message) {
    case WM_ERASEBKGND:
      result = 1;
      return true;
    case WM_PAINT: {
      PAINTSTRUCT paint;
      const HDC device = BeginPaint(window, &paint);
      ui::paint_dialog(window, device);
      EndPaint(window, &paint);
      result = 0;
      return true;
    }
    case WM_MEASUREITEM: {
      auto* item = reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
      if (item->CtlType == ODT_COMBOBOX) item->itemHeight = UINT(scale(28));
      result = TRUE;
      return true;
    }
    case WM_DRAWITEM: {
      const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
      if (item->CtlType == ODT_COMBOBOX) ui::draw_combo_item(*item);
      else ui::draw_button(*item);
      result = TRUE;
      return true;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORLISTBOX:
      result = ui::control_color(message, wparam, lparam, muted_id && GetDlgCtrlID(reinterpret_cast<HWND>(lparam)) == muted_id);
      return true;
    case WM_COMMAND:
      // Рамка поля под курсором ввода подсвечивается.
      if (HIWORD(wparam) == EN_SETFOCUS || HIWORD(wparam) == EN_KILLFOCUS) InvalidateRect(window, nullptr, FALSE);
      return false;
  }
  return false;
}

struct PromptField {
  std::wstring label;
  std::wstring value;
};
constexpr int kPromptCopy = 201, kPromptOpen = 202;
struct PromptState {
  std::string link;  // ссылка, которую можно скопировать или открыть заново
  std::vector<PromptField>* fields = nullptr;
  std::vector<HWND> edits;
  bool done = false, accepted = false;
};

LRESULT CALLBACK prompt_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* state = reinterpret_cast<PromptState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (LRESULT result = 0; dialog_message(window, message, wparam, lparam, result)) return result;
  if (state && message == WM_COMMAND && (LOWORD(wparam) == IDOK || LOWORD(wparam) == IDCANCEL)) {
    state->accepted = LOWORD(wparam) == IDOK;
    if (state->accepted)
      for (size_t i = 0; i < state->edits.size(); i++) {
        std::wstring text(size_t(GetWindowTextLengthW(state->edits[i])) + 1, L'\0');
        text.resize(size_t(GetWindowTextW(state->edits[i], text.data(), int(text.size()))));
        (*state->fields)[i].value = text;
      }
    state->done = true;
    return 0;
  }
  if (state && message == WM_CLOSE) {
    state->done = true;
    return 0;
  }
  if (state && message == WM_COMMAND && LOWORD(wparam) == kPromptCopy) {
    // Ссылка для случая, когда браузер не открылся сам или нужен другой браузер.
    copy_text(window, wide(state->link));
    SetWindowTextW(GetDlgItem(window, kPromptCopy), tr(L"Скопировано").c_str());
    return 0;
  }
  if (state && message == WM_COMMAND && LOWORD(wparam) == kPromptOpen) {
    platform::open_url(state->link);
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

// Небольшое модальное окно с пояснением и полями ввода. Возвращает false при отмене.
// Пока оно открыто, события партии продолжают обрабатываться.
bool prompt(const wchar_t* title, const std::wstring& text, std::vector<PromptField>& fields, const std::string& link = {}) {
  static const bool registered = [] {
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = prompt_proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    cls.lpszClassName = L"VotPrompt";
    return RegisterClassExW(&cls) != 0;
  }();
  (void)registered;
  const int margin = scale(18), row = scale(30), width = scale(540), text_height = scale(76);
  const int link_height = link.empty() ? 0 : row * 2 + scale(20);
  const int client_height = margin * 2 + text_height + link_height + int(fields.size()) * (row * 2 + scale(6)) + scale(50);
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, ex_style = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
  RECT frame{0, 0, width, client_height}, owner;
  AdjustWindowRectEx(&frame, style, FALSE, ex_style);
  GetWindowRect(app.window, &owner);
  const int w = frame.right - frame.left, h = frame.bottom - frame.top;
  const HWND dialog = CreateWindowExW(ex_style, L"VotPrompt", title, style, owner.left + (owner.right - owner.left - w) / 2,
                                      owner.top + (owner.bottom - owner.top - h) / 2, w, h, app.window, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
  if (!dialog) return false;
  ui::theme_frame(dialog);
  PromptState state;
  state.fields = &fields;
  state.link = link;
  const auto child = [&](const wchar_t* cls, const wchar_t* caption, DWORD child_style, int x, int y, int cx, int cy, int id,
                         DWORD child_ex = 0) {
    const HWND handle = CreateWindowExW(child_ex, cls, caption, WS_CHILD | WS_VISIBLE | child_style, x, y, cx, cy, dialog,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(handle, WM_SETFONT, WPARAM(ui::state.font), TRUE);
    return handle;
  };
  // Поле ввода стоит внутри рамки, которую рисует окно (ui::paint_dialog).
  const auto input = [&](const wchar_t* caption, DWORD edit_style, int x, int top, int cx, int cy, int id) {
    return child(L"EDIT", caption, edit_style | ES_AUTOHSCROLL, x + scale(9), top + scale(6), cx - scale(18), cy - scale(12), id);
  };
  int y = margin;
  child(L"STATIC", text.c_str(), SS_LEFT | SS_NOPREFIX, margin, y, width - 2 * margin, text_height, -1);
  y += text_height;
  if (!link.empty()) {
    input(wide(link).c_str(), ES_READONLY, margin, y, width - 2 * margin, row, 203);
    y += row + scale(8);
    ui::make_button(child(L"BUTTON", tr(L"Скопировать ссылку").c_str(), WS_TABSTOP | BS_OWNERDRAW, margin, y, scale(200), row, kPromptCopy),
                    ui::Icon::copy);
    ui::make_button(child(L"BUTTON", tr(L"Открыть в браузере").c_str(), WS_TABSTOP | BS_OWNERDRAW, margin + scale(210), y, scale(200), row, kPromptOpen),
                    ui::Icon::globe);
    y += row + scale(12);
  }
  for (const PromptField& field : fields) {
    child(L"STATIC", field.label.c_str(), SS_LEFT | SS_NOPREFIX, margin, y, width - 2 * margin, row - scale(4), -1);
    y += row - scale(2);
    state.edits.push_back(input(field.value.c_str(), WS_TABSTOP, margin, y, width - 2 * margin, row, 100 + int(state.edits.size())));
    y += row + scale(6);
  }
  y += scale(6);
  ui::make_button(child(L"BUTTON", tr(L"Готово").c_str(), WS_TABSTOP | BS_OWNERDRAW, width - margin - scale(250), y, scale(120), scale(32), IDOK),
                  ui::Icon::check, true);
  ui::make_button(child(L"BUTTON", tr(L"Отмена").c_str(), WS_TABSTOP | BS_OWNERDRAW, width - margin - scale(120), y, scale(120), scale(32), IDCANCEL),
                  ui::Icon::cross);
  SetWindowLongPtrW(dialog, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));

  EnableWindow(app.window, FALSE);
  app.prompt_open = true;
  ShowWindow(dialog, SW_SHOW);
  if (!state.edits.empty()) SetFocus(state.edits[0]);
  MSG message;
  while (!state.done) {
    const BOOL got = GetMessageW(&message, nullptr, 0, 0);
    if (got <= 0) {
      if (got == 0) PostQuitMessage(int(message.wParam));
      break;
    }
    if (IsDialogMessageW(dialog, &message)) continue;
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  EnableWindow(app.window, TRUE);
  app.prompt_open = false;
  SetWindowLongPtrW(dialog, GWLP_USERDATA, 0);
  DestroyWindow(dialog);
  SetForegroundWindow(app.window);
  return state.accepted;
}

void warn(const std::exception& failure) {
  MessageBoxW(app.window, tr_text(mask_secrets(failure.what())).c_str(), L"VOT", MB_OK | MB_ICONWARNING);
}

void start_login() {
  accounts::Accounts::LoginRequest request;
  try {
    request = app.accounts->begin_login();
  } catch (const std::exception& failure) {
    warn(failure);
    return;
  }
  platform::open_url(request.url);
  std::vector<PromptField> fields{{tr(L"Код из Яндекса"), L""}};
  if (!prompt(tr(L"Вход в Яндекс").c_str(),
              tr(L"В браузере открылась страница Яндекса. Войдите в нужный аккаунт и введите сюда показанный код целиком, "
                 L"включая буквы. Если браузер не открылся, скопируйте ссылку ниже и откройте её сами."),
              fields, request.url)) {
    app.accounts->cancel_login(request.state);
    return;
  }
  // Повторный вход: партия ждёт конкретный аккаунт, либо выбранному аккаунту нужен вход.
  std::string expected = app.waiting_account;
  if (expected.empty())
    for (const auto& account : app.account_list)
      if (account.id == selected_account() && account.state == accounts::State::needs_login) expected = account.id;
  const std::string code = trimmed(utf8(fields[0].value));
  run_account_task(tr(L"Вход: обмен кода и проверка в Яндекс ID…"), [request, code, expected]() -> std::function<void()> {
    accounts::Accounts::LoginResult result;
    try {
      result = app.accounts->complete_login(request.state, code, expected, &app.account_cancel);
    } catch (...) {
      app.accounts->cancel_login(request.state);  // код одноразовый: следующая попытка начнётся с новой ссылки
      throw;
    }
    return [result, request] {
      accounts::Account account = result.account;
      if (result.outcome == accounts::Accounts::LoginOutcome::other_user) {
        const std::wstring question = fmt(L"Вы вошли как {0}, а не в аккаунт, которого ждёт программа. Прежний аккаунт не изменён."
                                          L"\n\nДобавить {0} отдельным аккаунтом?",
                                          {wide(account.login)});
        if (MessageBoxW(app.window, question.c_str(), L"VOT", MB_YESNO | MB_ICONQUESTION) != IDYES) {
          app.accounts->cancel_login(request.state);
          refresh_accounts();
          return;
        }
        try {
          account = app.accounts->accept_other_user(request.state);
        } catch (const std::exception& failure) {
          warn(failure);
          return;
        }
      }
      // Во время партии выбор аккаунта по умолчанию не меняется: он действует со следующей партии.
      refresh_accounts(running() ? std::string() : account.id);
      save_settings_quietly();
      if (running() && account.id == app.batch_account) {
        app.waiting_account.clear();
        app.batch->account_updated();  // ожидающие задания продолжают с того же места
      }
    };
  });
}

void check_account() {
  const std::string id = selected_account();
  if (id.empty()) return;
  run_account_task(tr(L"Проверка входа в Яндекс ID…"), [id]() -> std::function<void()> {
    app.accounts->check(id, &app.account_cancel);
    return nullptr;
  });
}

void remove_account() {
  const std::string id = selected_account();
  if (id.empty()) return;
  if (running() && id == app.batch_account) {
    MessageBoxW(app.window, tr(L"Этот аккаунт занят идущей партией. Остановите её или дождитесь завершения.").c_str(), L"VOT",
                MB_OK | MB_ICONINFORMATION);
    return;
  }
  if (MessageBoxW(app.window, tr(L"Удалить вход этого аккаунта с компьютера? Готовые видео и квитанции останутся.").c_str(), L"VOT",
                  MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
    return;
  app.accounts->remove(id);
  refresh_accounts();
  save_settings_quietly();
}

void edit_own_client() {
  const std::string current = app.accounts->own_client_id();
  if (!current.empty()) {
    const std::wstring question = fmt(L"Сейчас включена своя регистрация OAuth: {0}.\n\nДа — заменить ID и секрет.\nНет — вернуться "
                                      L"к встроенной регистрации (вход раз в год).",
                                      {wide(current)});
    const int answer = MessageBoxW(app.window, question.c_str(), L"VOT", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (answer == IDCANCEL) return;
    if (answer == IDNO) {
      app.accounts->set_own_client(std::nullopt);
      refresh_accounts();
      return;
    }
  }
  std::vector<PromptField> fields{{tr(L"ID приложения (ClientID)"), L""}, {tr(L"Секрет приложения (Client secret)"), L""}};
  if (!prompt(tr(L"Своя регистрация OAuth").c_str(),
              tr(L"Со своей регистрацией вход продлевается автоматически. В кабинете oauth.yandex.ru у приложения должен быть "
                 L"Redirect URI https://oauth.yandex.ru/verification_code. ID и секрет хранятся только на этом компьютере."),
              fields))
    return;
  try {
    app.accounts->set_own_client(accounts::OwnClient{utf8(fields[0].value), utf8(fields[1].value)});
  } catch (const std::exception& failure) {
    warn(failure);
    return;
  }
  refresh_accounts();
  MessageBoxW(app.window, tr(L"Сохранено. Войдите заново: новые входы пойдут через эту регистрацию и будут продлеваться сами.").c_str(),
              L"VOT", MB_OK | MB_ICONINFORMATION);
}

// ---- Окно «Соединение» ----

std::string percent_decode(const std::string& text) {
  std::string out;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
      out += char(std::stoi(text.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      out += text[i];
    }
  }
  return out;
}

struct ProxyParts {
  std::string host, port, user, password;
};

// Разбирает адрес вида socks5h://логин:пароль@узел:порт, который выдаёт normalize_proxy.
ProxyParts split_proxy(const std::string& proxy) {
  ProxyParts parts;
  std::string rest = proxy.substr(std::min(proxy.size(), proxy.find("://") == std::string::npos ? 0 : proxy.find("://") + 3));
  if (const size_t at = rest.rfind('@'); at != std::string::npos) {
    const std::string credentials = rest.substr(0, at);
    rest = rest.substr(at + 1);
    const size_t colon = credentials.find(':');
    parts.user = percent_decode(credentials.substr(0, colon));
    if (colon != std::string::npos) parts.password = percent_decode(credentials.substr(colon + 1));
  }
  const size_t colon = rest.rfind(':');
  parts.host = rest.substr(0, colon);
  if (colon != std::string::npos) parts.port = rest.substr(colon + 1);
  return parts;
}

std::string join_proxy(const ProxyParts& parts) {
  if (trimmed(parts.host).empty() || trimmed(parts.port).empty()) throw Error("Укажите узел и порт SOCKS5.");
  std::string credentials;
  if (!parts.user.empty() || !parts.password.empty())
    credentials = network::url_encode(parts.user) + ":" + network::url_encode(parts.password) + "@";
  return network::normalize_proxy("socks5://" + credentials + trimmed(parts.host) + ":" + trimmed(parts.port));
}

std::string custom_proxy() {
  try {
    return platform::unprotect(read_text(app.layout.state() / "proxy.secret"));
  } catch (const Error&) {
    return {};
  }
}

// Строка о соединении в главном окне: без логина и пароля.
std::wstring connection_summary() {
  std::wstring text = tr(L"Прямое");
  if (app.connection_index == 1) {
    const ProxyParts parts = split_proxy(custom_proxy());
    text = L"SOCKS5 · " + wide(parts.host + ":" + parts.port);
  }
  return text;
}

void show_connection_summary() { SetWindowTextW(control(kConnection), connection_summary().c_str()); }

constexpr UINT WM_APP_PROXY_CHECK = WM_APP + 3;
enum ConnectionId : int { kRadioDirect = 300, kRadioCustom, kProxyHost, kProxyPort, kProxyUser, kProxyPassword,
                          kProxyCheck, kProxyStatus };

struct ConnectionState {
  bool done = false, accepted = false;
  CancelToken cancel;
  std::thread worker;
};

std::string dialog_text(HWND dialog, int id) {
  const HWND handle = GetDlgItem(dialog, id);
  std::wstring text(size_t(GetWindowTextLengthW(handle)) + 1, L'\0');
  text.resize(size_t(GetWindowTextW(handle, text.data(), int(text.size()))));
  return utf8(text);
}

// 0 — прямое соединение, 1 — свой SOCKS5.
int dialog_choice(HWND dialog) { return SendMessageW(GetDlgItem(dialog, kRadioCustom), BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0; }

// Адрес прокси по состоянию окна. Пустая строка — прямое соединение. Бросает Error, если адрес не задан.
std::string dialog_proxy(HWND dialog) {
  const int choice = dialog_choice(dialog);
  if (choice == 0) return {};
  return join_proxy({dialog_text(dialog, kProxyHost), dialog_text(dialog, kProxyPort), dialog_text(dialog, kProxyUser),
                     dialog_text(dialog, kProxyPassword)});
}

LRESULT CALLBACK connection_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* state = reinterpret_cast<ConnectionState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (LRESULT result = 0; dialog_message(window, message, wparam, lparam, result, kProxyStatus)) return result;
  const auto status = [&](const std::wstring& text) { SetWindowTextW(GetDlgItem(window, kProxyStatus), text.c_str()); };
  const auto enable_fields = [&] {
    const bool custom = dialog_choice(window) == 1;
    for (int id : {kProxyHost, kProxyPort, kProxyUser, kProxyPassword}) EnableWindow(GetDlgItem(window, id), custom);
    InvalidateRect(window, nullptr, FALSE);  // рамки полей повторяют их доступность
  };
  if (state && message == WM_COMMAND) {
    const int id = LOWORD(wparam);
    if (id == kRadioDirect || id == kRadioCustom) {
      enable_fields();
      status(L"");
    } else if (id == kProxyCheck) {
      // Проверка идёт вне потока окна: запрос к Яндекс ID через выбранное соединение, без токена.
      if (state->worker.joinable()) state->worker.join();
      std::string proxy;
      try {
        proxy = dialog_proxy(window);
      } catch (const std::exception& failure) {
        status(tr_text(failure.what()));
        return 0;
      }
      EnableWindow(GetDlgItem(window, kProxyCheck), FALSE);
      status(tr(L"Проверяю соединение…"));
      state->worker = std::thread([proxy, window, cancel = &state->cancel] {
        auto result = std::make_unique<std::wstring>();
        try {
          network::Request request;
          request.url = "https://login.yandex.ru/info?format=json";
          request.timeout_seconds = 20;
          const network::Response response = network::make_transport(proxy)->send(request, cancel);
          *result = fmt(proxy.empty() ? L"Прямое соединение работает: Яндекс ответил (HTTP {0})." : L"Прокси работает: Яндекс ответил (HTTP {0}).",
                        {std::to_wstring(response.status)});
        } catch (const Cancelled&) {
          return;
        } catch (const std::exception& failure) {
          *result = fmt(L"Не получилось. {0}", {tr_text(mask_secrets(failure.what()))});
        }
        if (PostMessageW(window, WM_APP_PROXY_CHECK, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
      });
    } else if (id == IDOK) {
      static const char* names[] = {"direct", "custom"};
      const int choice = dialog_choice(window);
      try {
        if (choice == 1) {
          fs::create_directories(app.layout.state());
          write_file_atomic(app.layout.state() / "proxy.secret", platform::protect(dialog_proxy(window)));
        }
        apply_connection(names[choice]);
      } catch (const std::exception& failure) {
        status(tr_text(mask_secrets(failure.what())));
        return 0;
      }
      app.connection_index = choice;
      state->accepted = state->done = true;
    } else if (id == IDCANCEL) {
      state->done = true;
    }
    return 0;
  }
  if (state && message == WM_APP_PROXY_CHECK) {
    const std::unique_ptr<std::wstring> result(reinterpret_cast<std::wstring*>(lparam));
    status(*result);
    EnableWindow(GetDlgItem(window, kProxyCheck), TRUE);
    return 0;
  }
  if (state && message == WM_CLOSE) {
    state->done = true;
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

// Отдельное окно выбора соединения: прямое или свой SOCKS5 по полям, с проверкой.
// Открывается из окна настроек; на время работы недоступным становится окно-владелец.
void connection_dialog(HWND owner_window) {
  static const bool registered = [] {
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = connection_proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    cls.lpszClassName = L"VotConnection";
    return RegisterClassExW(&cls) != 0;
  }();
  (void)registered;
  const int margin = scale(20), row = scale(30), width = scale(560), step = scale(38);
  const int client_height = margin * 2 + scale(52) + step * 5 + scale(56) + scale(44);
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, ex_style = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
  RECT frame{0, 0, width, client_height}, owner;
  AdjustWindowRectEx(&frame, style, FALSE, ex_style);
  GetWindowRect(owner_window, &owner);
  const int w = frame.right - frame.left, h = frame.bottom - frame.top;
  const HWND dialog = CreateWindowExW(ex_style, L"VotConnection", tr(L"Соединение").c_str(), style, owner.left + (owner.right - owner.left - w) / 2,
                                      owner.top + (owner.bottom - owner.top - h) / 2, w, h, owner_window, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
  if (!dialog) return;
  ui::theme_frame(dialog);
  const auto child = [&](const wchar_t* cls, const wchar_t* caption, DWORD child_style, int x, int y, int cx, int cy, int id,
                         DWORD child_ex = 0) {
    const HWND handle = CreateWindowExW(child_ex, cls, caption, WS_CHILD | WS_VISIBLE | child_style, x, y, cx, cy, dialog,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(handle, WM_SETFONT, WPARAM(ui::state.font), TRUE);
    return handle;
  };
  const ProxyParts parts = split_proxy(custom_proxy());
  const int inner = width - 2 * margin;
  int y = margin;
  child(L"STATIC",
        tr(L"Через выбранное соединение идут вход, проверка аккаунта и служебные запросы перевода. Готовая озвучка "
           L"скачивается напрямую.").c_str(),
        SS_LEFT | SS_NOPREFIX, margin, y, inner, scale(44), -1);
  y += scale(52);
  const auto input = [&](const std::string& value, DWORD edit_style, int x, int top, int cx, int id) {
    return child(L"EDIT", wide(value).c_str(), WS_TABSTOP | ES_AUTOHSCROLL | edit_style, x + scale(9), top + scale(6), cx - scale(18),
                 row - scale(12), id);
  };
  ui::make_radio(child(L"BUTTON", tr(L"Прямое соединение").c_str(), WS_TABSTOP | WS_GROUP | BS_OWNERDRAW, margin, y, inner, row, kRadioDirect));
  y += step;
  ui::make_radio(child(L"BUTTON", tr(L"Свой прокси SOCKS5").c_str(), WS_TABSTOP | BS_OWNERDRAW, margin, y, inner, row, kRadioCustom));
  y += step;
  const int indent = margin + scale(27), label = scale(64);
  child(L"STATIC", tr(L"Узел").c_str(), SS_LEFT | SS_CENTERIMAGE, indent, y, label, row, -1);
  input(parts.host, WS_GROUP, indent + label, y, scale(250), kProxyHost);
  child(L"STATIC", tr(L"Порт").c_str(), SS_LEFT | SS_CENTERIMAGE, indent + label + scale(266), y, scale(48), row, -1);
  input(parts.port, ES_NUMBER, indent + label + scale(314), y, scale(90), kProxyPort);
  y += step;
  child(L"STATIC", tr(L"Логин").c_str(), SS_LEFT | SS_CENTERIMAGE, indent, y, label, row, -1);
  input(parts.user, 0, indent + label, y, scale(170), kProxyUser);
  child(L"STATIC", tr(L"Пароль").c_str(), SS_LEFT | SS_CENTERIMAGE, indent + label + scale(186), y, scale(64), row, -1);
  input(parts.password, ES_PASSWORD, indent + label + scale(250), y, scale(154), kProxyPassword);
  y += step + scale(4);
  ui::make_button(child(L"BUTTON", tr(L"Проверить соединение").c_str(), WS_TABSTOP | BS_OWNERDRAW, margin, y, scale(230), scale(32), kProxyCheck),
                  ui::Icon::pulse);
  y += step + scale(2);
  child(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, margin, y, inner, scale(52), kProxyStatus);
  y += scale(56);
  ui::make_button(child(L"BUTTON", tr(L"Готово").c_str(), WS_TABSTOP | BS_OWNERDRAW, width - margin - scale(250), y, scale(120), scale(32), IDOK),
                  ui::Icon::check, true);
  ui::make_button(child(L"BUTTON", tr(L"Отмена").c_str(), WS_TABSTOP | BS_OWNERDRAW, width - margin - scale(120), y, scale(120), scale(32), IDCANCEL),
                  ui::Icon::cross);
  const int current = app.connection_index == 1 ? 1 : 0;
  SendMessageW(GetDlgItem(dialog, current ? kRadioCustom : kRadioDirect), BM_SETCHECK, BST_CHECKED, 0);
  for (int id : {kProxyHost, kProxyPort, kProxyUser, kProxyPassword}) EnableWindow(GetDlgItem(dialog, id), current == 1);

  ConnectionState state;
  SetWindowLongPtrW(dialog, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
  const bool prompt_was_open = app.prompt_open;
  EnableWindow(owner_window, FALSE);
  app.prompt_open = true;
  ShowWindow(dialog, SW_SHOW);
  MSG message;
  while (!state.done) {
    const BOOL got = GetMessageW(&message, nullptr, 0, 0);
    if (got <= 0) {
      if (got == 0) PostQuitMessage(int(message.wParam));
      break;
    }
    if (IsDialogMessageW(dialog, &message)) continue;
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  state.cancel.cancel();  // незавершённая проверка не задерживает закрытие
  if (state.worker.joinable()) state.worker.join();
  EnableWindow(owner_window, TRUE);
  app.prompt_open = prompt_was_open;
  SetWindowLongPtrW(dialog, GWLP_USERDATA, 0);
  DestroyWindow(dialog);
  SetForegroundWindow(owner_window);
  if (state.accepted) {
    show_connection_summary();
    save_settings_quietly();
  }
}

// ---- Проверка обновлений ----

// Новая версия приложения: строка внизу окна, пока партии нет.
void show_update_notice() {
  if (running()) return;
  const updates::Status status = app.checker->status();
  if (status.available)
    SetWindowTextW(control(kTraffic), fmt(L"Доступна новая версия VOT: {0}. Страница загрузки открывается из настроек.", {wide(status.latest)}).c_str());
}

// Запрос последнего релиза в фоне. Программа только сообщает о новой версии: ничего не скачивает и не ставит.
void start_update_check() {
  if (app.update_busy) return;
  if (app.update_thread.joinable()) app.update_thread.join();
  app.update_busy = true;
  app.update_thread = std::thread([window = app.window] {
    try {
      app.checker->check(&app.update_cancel);
    } catch (const std::exception&) {
      // Остановка при закрытии окна; сбои сети проверка записывает в состояние сама.
    }
    PostMessageW(window, WM_APP_UPDATE, 0, 0);
  });
}

// Строка состояния из предложений, каждое переведено каталогом.
std::wstring status_line(const std::vector<std::string>& parts) {
  std::wstring text;
  for (const std::string& part : parts) text += (text.empty() ? L"" : L" ") + tr_text(part);
  return text;
}

// ---- Окно «Настройки» ----

enum SettingsId : int {
  kSetUpdate = 400, kSetCache, kSetHint, kSetCacheDir, kSetCachePick, kSetCacheDefault, kSetCacheSize, kSetCacheClear,
  kSetJournalDir, kSetJournalPick, kSetJournalDefault, kSetConnection, kSetConnectionSetup,
  kSetInterval, kSetUpdateState, kSetCheckNow, kSetOpenPage, kSetJournal
};
struct SettingsState {
  bool done = false, accepted = false;
  std::function<void(int)> command;  // кнопки окна, кроме «Готово» и «Отмена»
  std::function<void()> updated;     // фоновая проверка обновлений завершилась
};

LRESULT CALLBACK settings_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* state = reinterpret_cast<SettingsState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (LRESULT result = 0; dialog_message(window, message, wparam, lparam, result, kSetHint)) return result;
  if (state && message == WM_COMMAND && (LOWORD(wparam) == IDOK || LOWORD(wparam) == IDCANCEL)) {
    state->accepted = LOWORD(wparam) == IDOK;
    state->done = true;
    return 0;
  }
  if (state && message == WM_COMMAND && HIWORD(wparam) == BN_CLICKED && state->command) {
    switch (LOWORD(wparam)) {
      case kSetCachePick:
      case kSetCacheDefault:
      case kSetCacheClear:
      case kSetJournalPick:
      case kSetJournalDefault:
      case kSetConnectionSetup:
      case kSetCheckNow:
      case kSetOpenPage:
        state->command(LOWORD(wparam));
        return 0;
    }
  }
  if (state && message == WM_APP_UPDATE && state->updated) {
    state->updated();
    return 0;
  }
  if (state && message == WM_CLOSE) {
    state->done = true;
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

// Размер на диске словами: дробная часть отделяется так, как принято у пользователя.
std::wstring size_text(uint64_t bytes) {
  wchar_t separator[8] = L".";
  GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SDECIMAL, separator, 8);
  const auto number = [&](double value, int digits) {
    wchar_t buffer[32];
    swprintf(buffer, 32, L"%.*f", digits, value);
    std::wstring text = buffer;
    if (const size_t dot = text.find(L'.'); dot != std::wstring::npos) text.replace(dot, 1, separator);
    return text;
  };
  if (bytes >= (1ull << 30)) return fmt(L"{0} ГБ", {number(double(bytes) / double(1ull << 30), 2)});
  if (bytes >= (1ull << 20)) return fmt(L"{0} МБ", {number(double(bytes) / double(1ull << 20), 1)});
  return fmt(L"{0} КБ", {number(std::max(1.0, double(bytes) / 1024.0), 0)});
}

// Настройки, которые меняют редко: проверка обновлений и её срок, кэш озвучки и его папка, журнал диагностики
// и его папка, соединение. Флажки, срок и папки сохраняются по кнопке «Готово»; кэш очищается сразу.
void settings_dialog() {
  static const bool registered = [] {
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.lpfnWndProc = settings_proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    cls.lpszClassName = L"VotSettings";
    return RegisterClassExW(&cls) != 0;
  }();
  (void)registered;
  const jobs::Settings settings = jobs::Settings::load(app.layout);
  const int margin = scale(22), row = scale(30), width = scale(660), hint = 2 * ui::state.text_height + scale(6);
  const int inner = width - 2 * margin, indent = scale(27), gap = scale(8);
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, ex_style = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
  // Высота окна становится известна после расстановки элементов.
  const HWND dialog = CreateWindowExW(ex_style, L"VotSettings", tr(L"Настройки").c_str(), style, 0, 0, width, scale(400), app.window,
                                      nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!dialog) return;
  ui::theme_frame(dialog);
  const auto child = [&](const wchar_t* cls, const std::wstring& caption, DWORD child_style, int x, int y, int cx, int cy, int id) {
    const HWND handle = CreateWindowExW(0, cls, caption.c_str(), WS_CHILD | WS_VISIBLE | child_style, x, y, cx, cy, dialog,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(handle, WM_SETFONT, WPARAM(ui::state.font), TRUE);
    return handle;
  };
  const auto push = [&](const wchar_t* russian, ui::Icon icon, int x, int y, int cx, int id) {
    const HWND handle = child(L"BUTTON", tr(russian), WS_TABSTOP | BS_OWNERDRAW, x, y, cx, row, id);
    ui::make_button(handle, icon);
    return handle;
  };
  // Строка выбора папки: поле с путём только для чтения, «Выбрать…» и «По умолчанию».
  const int pick_width = scale(118), default_width = scale(150);
  const int path_width = inner - pick_width - default_width - 2 * gap;
  const auto path_row = [&](int y, int field_id, int pick_id, int default_id) {
    const HWND field = child(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_READONLY, margin + scale(9), y + scale(6),
                             path_width - scale(18), row - scale(12), field_id);
    push(L"Выбрать…", ui::Icon::folder, margin + path_width + gap, y, pick_width, pick_id);
    push(L"По умолчанию", ui::Icon::refresh, margin + path_width + gap + pick_width + gap, y, default_width, default_id);
    return field;
  };
  const bool busy = running();  // идущая партия пользуется кэшем и соединением

  // Проверка обновлений: флажок и срок в одной строке, под ними состояние и две кнопки.
  int y = margin;
  const int interval_width = scale(170);
  const HWND update = child(L"BUTTON", tr(L"Проверка обновлений"), WS_TABSTOP | WS_GROUP | BS_OWNERDRAW, margin, y,
                            inner - interval_width - gap, row, kSetUpdate);
  ui::make_check(update);
  const HWND interval = child(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS,
                              margin + inner - interval_width, y, interval_width, scale(240), kSetInterval);
  ui::make_combo(interval, false);
  ui::fit_combo(interval, row);
  static const int kDays[] = {1, 3, 7, 30};
  static const wchar_t* kTerms[] = {L"День", L"3 дня", L"7 дней", L"Месяц"};
  for (int i = 0; i < 4; i++) {
    SendMessageW(interval, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(tr(kTerms[i]).c_str()));
    if (kDays[i] == updates::normal_interval(settings.update_interval)) SendMessageW(interval, CB_SETCURSEL, WPARAM(i), 0);
  }
  y += row + scale(2);
  const HWND update_state = child(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, margin + indent, y, inner - indent, hint, kSetUpdateState);
  y += hint + scale(4);
  const int check_width = scale(210), page_width = scale(250);
  const HWND check_now = push(L"Проверить сейчас", ui::Icon::refresh, margin + indent, y, check_width, kSetCheckNow);
  const HWND open_page = push(L"Открыть страницу версии", ui::Icon::globe, margin + indent + check_width + gap, y, page_width, kSetOpenPage);
  y += row + scale(16);

  const HWND cache = child(L"BUTTON", tr(L"Кэш озвучки"), WS_TABSTOP | BS_OWNERDRAW, margin, y, inner, row, kSetCache);
  ui::make_check(cache);
  y += row;
  child(L"STATIC", tr(L"Готовая озвучка хранится на диске и не заказывается повторно. Действует со следующей партии."),
        SS_LEFT | SS_NOPREFIX, margin + indent, y, inner - indent, hint, kSetHint);
  y += hint + scale(6);
  child(L"STATIC", tr(L"Папка кэша"), SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS, margin, y, inner, row - scale(4), -1);
  y += row - scale(2);
  const HWND cache_field = path_row(y, kSetCacheDir, kSetCachePick, kSetCacheDefault);
  y += row + scale(8);
  const int clear_width = scale(190);
  const HWND cache_size = child(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS, margin, y,
                                inner - clear_width - gap, row, kSetCacheSize);
  const HWND cache_clear = push(L"Очистить кэш", ui::Icon::trash, margin + inner - clear_width, y, clear_width, kSetCacheClear);
  y += row + scale(2);
  child(L"STATIC",
        tr(busy ? L"Идёт перевод: папку кэша, очистку кэша и соединение можно менять после его завершения."
                : L"Новая папка действует со следующей партии. Озвучка из прежней папки в неё не переносится."),
        SS_LEFT | SS_NOPREFIX, margin, y, inner, hint, kSetHint);
  y += hint + scale(12);

  const HWND journal = child(L"BUTTON", tr(L"Журнал диагностики"), WS_TABSTOP | BS_OWNERDRAW, margin, y, inner, row, kSetJournal);
  ui::make_check(journal);
  y += row;
  child(L"STATIC", tr(L"Подробная запись хода работы. Токены и ссылки в неё не попадают."), SS_LEFT | SS_NOPREFIX, margin + indent, y,
        inner - indent, ui::state.text_height + scale(4), kSetHint);
  y += ui::state.text_height + scale(8);
  child(L"STATIC", tr(L"Папка журнала диагностики"), SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS, margin, y, inner,
        row - scale(4), -1);
  y += row - scale(2);
  const HWND journal_field = path_row(y, kSetJournalDir, kSetJournalPick, kSetJournalDefault);
  y += row + scale(14);

  const int setup_width = scale(150), connection_label = scale(118);
  child(L"STATIC", tr(L"Соединение"), SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS, margin, y, connection_label, row, -1);
  const HWND connection = child(L"STATIC", connection_summary(), SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS,
                                margin + connection_label, y, inner - connection_label - setup_width - gap, row, kSetConnection);
  const HWND connection_setup = push(L"Настроить…", ui::Icon::gear, margin + inner - setup_width, y, setup_width, kSetConnectionSetup);
  y += row + scale(20);

  ui::make_button(child(L"BUTTON", tr(L"Готово"), WS_TABSTOP | BS_OWNERDRAW, width - margin - scale(250), y, scale(120), scale(32), IDOK),
                  ui::Icon::check, true);
  ui::make_button(child(L"BUTTON", tr(L"Отмена"), WS_TABSTOP | BS_OWNERDRAW, width - margin - scale(120), y, scale(120), scale(32), IDCANCEL),
                  ui::Icon::cross);
  y += scale(32) + margin;
  {
    RECT frame{0, 0, width, y}, owner;
    AdjustWindowRectEx(&frame, style, FALSE, ex_style);
    GetWindowRect(app.window, &owner);
    const int w = frame.right - frame.left, h = frame.bottom - frame.top;
    // Окно по центру главного, но целиком в рабочей области экрана.
    MONITORINFO monitor{};
    monitor.cbSize = sizeof monitor;
    GetMonitorInfoW(MonitorFromWindow(app.window, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& area = monitor.rcWork;
    const int left = std::clamp(int(owner.left + (owner.right - owner.left - w) / 2), int(area.left), std::max(int(area.left), int(area.right) - w));
    const int top = std::clamp(int(owner.top + (owner.bottom - owner.top - h) / 2), int(area.top), std::max(int(area.top), int(area.bottom) - h));
    SetWindowPos(dialog, nullptr, left, top, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
  }
  SendMessageW(update, BM_SETCHECK, settings.check_updates ? BST_CHECKED : BST_UNCHECKED, 0);
  SendMessageW(cache, BM_SETCHECK, settings.audio_cache ? BST_CHECKED : BST_UNCHECKED, 0);
  SendMessageW(journal, BM_SETCHECK, settings.journal ? BST_CHECKED : BST_UNCHECKED, 0);
  for (const HWND handle : {GetDlgItem(dialog, kSetCachePick), GetDlgItem(dialog, kSetCacheDefault), cache_clear, connection_setup})
    EnableWindow(handle, !busy);
  EnableWindow(connection_setup, !busy && !app.account_busy);

  // Состояние проверки как есть: установленная версия, последняя известная и причина, если проверить не удалось.
  const auto show_updates = [&] {
    const updates::Status status = app.checker->status();
    SetWindowTextW(update_state, app.update_busy ? tr(L"Идёт проверка…").c_str() : status_line(status.lines).c_str());
    EnableWindow(check_now, !app.update_busy && !updates::repository().empty());
    EnableWindow(open_page, status.available);
  };
  show_updates();
  // Выбранные в окне папки: пустая строка — папка по умолчанию внутри state рядом с программой.
  jobs::Settings chosen = settings;
  const auto show_paths = [&] {
    SetWindowTextW(cache_field, chosen.cache_directory(app.layout).wstring().c_str());
    SetWindowTextW(journal_field, chosen.journal_directory(app.layout).wstring().c_str());
    std::wstring size = tr(L"Кэш пуст");
    bool empty = true;
    try {
      const provider::CacheUsage usage = provider::cache_usage(chosen.cache_directory(app.layout));
      empty = usage.files == 0 && usage.bytes == 0;
      if (!empty) size = fmt(L"Размер кэша: {0}, файлов озвучки: {1}", {size_text(usage.bytes), std::to_wstring(usage.files)});
    } catch (const std::exception&) {
    }
    SetWindowTextW(cache_size, size.c_str());
    EnableWindow(cache_clear, !busy && !empty);
  };
  show_paths();

  SettingsState state;
  state.updated = show_updates;
  state.command = [&](int id) {
    switch (id) {
      case kSetCheckNow:
        // Ручная проверка доступна всегда, и при выключенном флажке.
        start_update_check();
        show_updates();
        break;
      case kSetOpenPage: {
        const updates::Status status = app.checker->status();
        if (status.available) ShellExecuteW(dialog, L"open", wide(status.page).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
      }
      case kSetCachePick:
      case kSetJournalPick: {
        const std::wstring folder = pick(true, tr(id == kSetCachePick ? L"Папка кэша" : L"Папка журнала диагностики"), dialog);
        if (folder.empty()) break;
        (id == kSetCachePick ? chosen.cache_dir : chosen.journal_dir) = utf8(folder);
        show_paths();
        break;
      }
      case kSetCacheDefault:
        chosen.cache_dir.clear();
        show_paths();
        break;
      case kSetJournalDefault:
        chosen.journal_dir.clear();
        show_paths();
        break;
      case kSetCacheClear: {
        if (running()) break;
        const fs::path folder = chosen.cache_directory(app.layout);
        const provider::CacheUsage usage = provider::cache_usage(folder);
        const std::wstring question =
            fmt(L"Удалить сохранённую озвучку ({0})? Готовые видео и квитанции останутся, а озвучку для новых сборок придётся "
                L"заказывать заново.",
                {size_text(usage.bytes)});
        if (MessageBoxW(dialog, question.c_str(), L"VOT", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) break;
        provider::clear_cache(folder);
        show_paths();
        break;
      }
      case kSetConnectionSetup:
        connection_dialog(dialog);
        SetWindowTextW(connection, connection_summary().c_str());
        break;
    }
  };
  SetWindowLongPtrW(dialog, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
  EnableWindow(app.window, FALSE);
  app.prompt_open = true;
  app.settings_window = dialog;
  ShowWindow(dialog, SW_SHOW);
  SetFocus(update);
  MSG message;
  while (!state.done) {
    const BOOL got = GetMessageW(&message, nullptr, 0, 0);
    if (got <= 0) {
      if (got == 0) PostQuitMessage(int(message.wParam));
      break;
    }
    if (IsDialogMessageW(dialog, &message)) continue;
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  if (state.accepted) {
    try {
      // Остальные поля берутся с диска заново: за время, пока окно было открыто, их могли изменить партия и окно соединения.
      jobs::Settings saved = jobs::Settings::load(app.layout);
      saved.check_updates = SendMessageW(update, BM_GETCHECK, 0, 0) == BST_CHECKED;
      const LRESULT term = SendMessageW(interval, CB_GETCURSEL, 0, 0);
      saved.update_interval = term >= 0 && term < 4 ? kDays[term] : 1;
      saved.audio_cache = SendMessageW(cache, BM_GETCHECK, 0, 0) == BST_CHECKED;
      saved.journal = SendMessageW(journal, BM_GETCHECK, 0, 0) == BST_CHECKED;
      saved.cache_dir = chosen.cache_dir;
      saved.journal_dir = chosen.journal_dir;
      saved.save(app.layout);
      // Журнал включается, выключается и переходит в новую папку сразу, в том числе во время партии; кэш — со следующей.
      app.journal->set_directory(saved.journal_directory(app.layout));
      app.journal->set_enabled(saved.journal);
    } catch (const std::exception& failure) {
      MessageBoxW(dialog, tr_text(failure.what()).c_str(), L"VOT", MB_OK | MB_ICONWARNING);
    }
  }
  app.settings_window = nullptr;
  EnableWindow(app.window, TRUE);
  app.prompt_open = false;
  SetWindowLongPtrW(dialog, GWLP_USERDATA, 0);
  DestroyWindow(dialog);
  SetForegroundWindow(app.window);
}

// Плановое продление по таймеру и после сна. Работает молча; итог виден в строке состояния аккаунта.
void maintain_accounts() {
  // Пользователь вводит код или адрес: его операция не должна оказаться вытесненной фоновой.
  if (app.prompt_open || app.account_busy) return;
  run_account_task(L"", []() -> std::function<void()> {
    app.accounts->maintain(&app.account_cancel);
    return nullptr;
  });
}

// Первичная настройка при открытии окна: маршрут, список аккаунтов, таймер продления.
void start_accounts(const jobs::Settings& settings) {
  app.connection_index = settings.connection == "custom" ? 1 : 0;
  show_connection_summary();
  std::wstring route_problem;
  try {
    apply_connection(settings.connection);
  } catch (const std::exception& failure) {
    // Выбранный прокси не настроен: напрямую вместо него ничего не отправляется.
    app.transport.use(std::make_shared<BrokenTransport>(std::string("Соединение не настроено: ") + failure.what()));
    route_problem = fmt(L"Соединение не настроено: {0}", {tr_text(mask_secrets(failure.what()))});
  }
  refresh_accounts(settings.account);
  if (!route_problem.empty()) SetWindowTextW(control(kAccountStatus), route_problem.c_str());
  SetTimer(app.window, kMaintainTimer, 60 * 60 * 1000, nullptr);
  run_account_task(L"", []() -> std::function<void()> {
    app.accounts->maintain(&app.account_cancel);
    return [] {
      refresh_accounts();
    };
  });
}

// Применяет текущую палитру к частям окна, которые рисует система: заголовок, список, журнал.
void refresh_theme() {
  const bool dark = ui::state.colors.dark;
  // Заголовки перекрашиваются у всех окон программы: и у главного, и у открытых окон настроек и ввода.
  EnumThreadWindows(
      GetCurrentThreadId(),
      [](HWND window, LPARAM) -> BOOL {
        ui::theme_frame(window);
        return TRUE;
      },
      0);
  ui::theme_list(control(kList));
  SetWindowTheme(control(kLog), dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
  ui::set_icon(control(kTheme), dark ? ui::Icon::sun : ui::Icon::moon);
  ui::add_tip(app.window, control(kTheme), tr(dark ? L"Светлая тема" : L"Тёмная тема").c_str());
}

// Меню строки списка: открыть результат или скопировать сведения о файле.
void row_menu(int row) {
  if (row < 0 || size_t(row) >= app.rows.size()) return;
  select_row(row);
  const Row& item = app.rows[size_t(row)];
  const UINT available = IsWindowEnabled(control(kOpenResult)) ? MF_STRING : MF_STRING | MF_GRAYED;
  const HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, available, 1, tr(L"Открыть видео").c_str());
  AppendMenuW(menu, available, 2, tr(L"Показать в папке").c_str());
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, 3, tr(L"Скопировать сведения").c_str());
  POINT point;
  GetCursorPos(&point);
  const int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, app.window, nullptr);
  DestroyMenu(menu);
  if (chosen == 1) open_result(false);
  if (chosen == 2) open_result(true);
  if (chosen == 3) {
    std::wstring text = item.name + L"\r\n" + tr(row_state_name(item.state)) + (item.now.empty() ? L"" : L": " + item.now) + L"\r\n";
    for (const auto& [time, event] : item.log) text += time + L"  " + event + L"\r\n";
    copy_text(app.window, text);
  }
}

void on_command(int id, int notification) {
  switch (id) {
    case kPickFile:
    case kPickFolder:
    case kPickOutput: {
      const bool folder = id != kPickFile;
      const std::wstring chosen =
          pick(folder, tr(id == kPickOutput ? L"Папка результата" : folder ? L"Папка с видео" : L"Видео для перевода"));
      if (!chosen.empty()) SetWindowTextW(control(id == kPickOutput ? kOutput : kSource), chosen.c_str());
      break;
    }
    case kLogin:
      start_login();
      break;
    case kCheckAccount:
      check_account();
      break;
    case kRemoveAccount:
      remove_account();
      break;
    case kOwnClient:
      edit_own_client();
      break;
    case kAccount:
      if (notification == CBN_SELCHANGE) {
        show_account_status();
        update_account_controls();
        save_settings_quietly();  // аккаунт по умолчанию действует со следующей партии
      }
      break;
    case kTheme:
      ui::set_theme(!ui::state.colors.dark);
      refresh_theme();
      save_settings_quietly();
      RedrawWindow(app.window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
      break;
    case kFallback:
      if (notification == BN_CLICKED) save_settings_quietly();  // выбор запоминается сразу
      break;
    case kSettings:
      settings_dialog();
      break;
    case kUiLanguage: {
      // Пока список раскрыт, стрелки только перебирают строки: окно перестраивается, когда выбор сделан
      // и список закрыт. Иначе перестановка элементов сбивает раскрытый список.
      const bool dropped = SendMessageW(control(kUiLanguage), CB_GETDROPPEDSTATE, 0, 0) != 0;
      const std::string chosen = language_of(control(kUiLanguage));
      if (((notification == CBN_SELCHANGE && !dropped) || notification == CBN_CLOSEUP) && !chosen.empty() &&
          chosen != app.ui_language) {
        // Язык приложения меняется сразу: подписи, подсказки, списки и заголовки карточек.
        load_language(chosen);
        apply_texts();
        refresh_theme();
        show_account_status();
        show_connection_summary();
        if (!running() && !app.details) set_status(tr(L"Выберите видео или папку и нажмите «Начать»."));
        save_settings_quietly();
        layout_controls();
      }
      break;
    }
    case kClearLog:
      clear_shown_history();
      break;
    case kOpenResult:
      open_result(false);
      break;
    case kRevealResult:
      open_result(true);
      break;
    case kStart:
      if (!running()) start_batch();
      break;
    case kPause:
      if (running()) app.batch->pause();
      break;
    case kResume:
      if (running()) app.batch->resume();
      break;
    case kStop:
      if (running()) app.batch->stop();
      break;
  }
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case WM_CREATE: {
      app.window = window;
      ui::state.dpi = GetDpiForWindow(window);
      create_controls();
      apply_font();
      const jobs::Settings settings = jobs::Settings::load(app.layout);
      show_settings(settings);
      refresh_theme();
      start_accounts(settings);
      load_history();
      SetTimer(window, kUpdateTimer, 5000, nullptr);  // первая проверка обновлений — вскоре после запуска
      show_update_notice();
      app.journal->set_enabled(settings.journal);
      update_commands();
      set_status(tr(L"Выберите видео или папку и нажмите «Начать»."));
      DragAcceptFiles(window, TRUE);
      if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&app.taskbar))) && app.taskbar &&
          FAILED(app.taskbar->HrInit())) {
        app.taskbar->Release();
        app.taskbar = nullptr;
      }
      return 0;
    }
    case WM_SIZE:
      layout_controls();
      return 0;
    case WM_DPICHANGED: {
      ui::state.dpi = HIWORD(wparam);
      const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
      apply_font();
      SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                   suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
      layout_controls();
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;  // фон целиком рисует WM_PAINT
    case WM_PAINT: {
      PAINTSTRUCT paint;
      const HDC target = BeginPaint(window, &paint);
      paint_window(target);
      EndPaint(window, &paint);
      return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN: {
      const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lparam));
      return ui::control_color(message, wparam, lparam, id == kAccountStatus || id == kStatus || id == kTraffic);
    }
    case WM_MEASUREITEM: {
      auto* item = reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
      if (item->CtlType == ODT_COMBOBOX) item->itemHeight = UINT(scale(28));
      return TRUE;
    }
    case WM_DRAWITEM: {
      const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
      if (item->CtlType == ODT_COMBOBOX) ui::draw_combo_item(*item);
      else if (item->CtlID == kProgress) draw_progress(*item);
      else if (item->CtlID == kDetails) draw_details(*item);
      else ui::draw_button(*item);
      return TRUE;
    }
    case WM_NOTIFY: {
      const auto* header = reinterpret_cast<const NMHDR*>(lparam);
      if (header->idFrom != kList) break;
      if (header->code == NM_CUSTOMDRAW) return list_custom_draw(reinterpret_cast<NMLVCUSTOMDRAW*>(lparam));
      if (header->code == LVN_ITEMCHANGED) {
        const auto* change = reinterpret_cast<const NMLISTVIEW*>(lparam);
        if ((change->uNewState & LVIS_SELECTED) && !(change->uOldState & LVIS_SELECTED)) {
          if (!app.selecting) app.follow = false;  // дальше выбирает пользователь
          show_row(change->iItem);
        }
      } else if (header->code == NM_DBLCLK) {
        open_result(true);
      } else if (header->code == NM_RCLICK) {
        row_menu(reinterpret_cast<const NMITEMACTIVATE*>(lparam)->iItem);
      }
      break;
    }
    case WM_DROPFILES: {
      // Перетащенный файл или папка становится источником.
      const HDROP drop = reinterpret_cast<HDROP>(wparam);
      std::wstring path(size_t(DragQueryFileW(drop, 0, nullptr, 0)) + 1, L'\0');
      path.resize(DragQueryFileW(drop, 0, path.data(), UINT(path.size())));
      DragFinish(drop);
      if (!path.empty() && !running()) SetWindowTextW(control(kSource), path.c_str());
      return 0;
    }
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      info->ptMinTrackSize = {scale(1040), scale(700)};
      return 0;
    }
    case WM_COMMAND:
      // Рамка поля под курсором ввода подсвечивается.
      if (HIWORD(wparam) == EN_SETFOCUS || HIWORD(wparam) == EN_KILLFOCUS) {
        const int id = LOWORD(wparam);
        if (id == kSource || id == kOutput || id == kLimit) {
          app.focused_field = HIWORD(wparam) == EN_SETFOCUS ? id : 0;
          InvalidateRect(window, nullptr, FALSE);
        }
      }
      on_command(LOWORD(wparam), HIWORD(wparam));
      return 0;
    case WM_APP_ACCOUNT: {
      const std::unique_ptr<AccountDone> done(reinterpret_cast<AccountDone*>(lparam));
      app.account_busy = false;
      if (!done->error.empty()) MessageBoxW(window, tr_text(done->error).c_str(), L"VOT", MB_OK | MB_ICONWARNING);
      if (done->then) done->then();
      else refresh_accounts();
      return 0;
    }
    case WM_TIMER:
      if (wparam == kMaintainTimer) maintain_accounts();
      if (wparam == kUpdateTimer) {
        // При запуске и далее раз в полчаса: проверка идёт, если настройка включена и выбранный срок прошёл.
        SetTimer(window, kUpdateTimer, 30 * 60 * 1000, nullptr);
        try {
          const jobs::Settings saved = jobs::Settings::load(app.layout);
          if (saved.check_updates && app.checker->due(saved.update_interval)) start_update_check();
        } catch (const std::exception&) {
        }
      }
      if (wparam == kTrafficTimer) {
        show_traffic();
        show_running_status();
        InvalidateRect(control(kDetails), nullptr, FALSE);  // время работы над файлом
      }
      return 0;
    case WM_POWERBROADCAST:
      // После сна сроки сверяются сразу, не дожидаясь таймера.
      if (wparam == PBT_APMRESUMEAUTOMATIC) maintain_accounts();
      return TRUE;
    case WM_APP_UPDATE:
      if (app.update_thread.joinable()) app.update_thread.join();
      app.update_busy = false;
      show_update_notice();
      if (app.settings_window) PostMessageW(app.settings_window, WM_APP_UPDATE, 0, 0);
      return 0;
    case WM_APP_EVENT: {
      const std::unique_ptr<UiEvent> event(reinterpret_cast<UiEvent*>(lparam));
      on_event(*event);
      return 0;
    }
    case WM_CLOSE:
      if (running()) {
        if (app.state != jobs::BatchState::stopping) {
          const int answer = MessageBoxW(window,
                                         tr(L"Перевод ещё идёт.\n\nДа — остановить партию и закрыть окно. Подтверждённые результаты "
                                            L"сохранятся.\nНет — вернуться к переводу.").c_str(),
                                         L"VOT", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
          if (answer != IDYES || !running()) return 0;
          app.batch->stop();
        }
        app.close_after_stop = true;  // окно закроется, когда партия сообщит о завершении
        return 0;
      }
      DestroyWindow(window);
      return 0;
    case WM_DESTROY: {
      WINDOWPLACEMENT placement{};
      placement.length = sizeof placement;
      if (GetWindowPlacement(window, &placement)) {
        const RECT& normal = placement.rcNormalPosition;
        app.placement = {int(normal.left), int(normal.top), int(normal.right - normal.left), int(normal.bottom - normal.top),
                         placement.showCmd == SW_SHOWMAXIMIZED ? 1 : 0};
      }
      save_settings_quietly();
      save_history();
      KillTimer(window, kMaintainTimer);
      KillTimer(window, kTrafficTimer);
      KillTimer(window, kUpdateTimer);
      app.update_cancel.cancel();
      if (app.update_thread.joinable()) app.update_thread.join();
      if (app.taskbar) app.taskbar->Release();
      app.taskbar = nullptr;
      app.account_cancel.cancel();
      if (app.account_thread.joinable()) app.account_thread.join();
      PostQuitMessage(0);
      return 0;
    }
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
  INITCOMMONCONTROLSEX controls{sizeof controls, ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_BAR_CLASSES};
  InitCommonControlsEx(&controls);
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  Gdiplus::GdiplusStartupInput gdiplus_input;
  ULONG_PTR gdiplus_token = 0;
  Gdiplus::GdiplusStartup(&gdiplus_token, &gdiplus_input, nullptr);
  jobs::Settings settings;
  try {
    app.layout = results::Layout::discover();
    app.journal = std::make_unique<jobs::Journal>(jobs::Settings::load(app.layout).journal_directory(app.layout));
    {
      updates::Options options;
      options.layout = app.layout;
      options.repository = updates::repository();
      options.version = updates::version();
      app.update_transport = network::make_transport("");
      app.checker = std::make_unique<updates::Checker>(options, *app.update_transport);
    }
    app.transport.use(network::make_transport(""));
    app.accounts = std::make_unique<accounts::Accounts>(app.layout.state() / "accounts", app.transport, app.clock);
    app.gateway = std::make_unique<accounts::BatchGateway>(*app.accounts);
    settings = jobs::Settings::load(app.layout);
  } catch (const std::exception& failure) {
    MessageBoxW(nullptr, wide(failure.what()).c_str(), L"VOT", MB_OK | MB_ICONERROR);
    return 1;
  }
  ui::set_theme(settings.theme == "dark");
  app.catalog.set_master(resource_text(L"LANG_RU"));
  load_language(settings.ui_language);

  WNDCLASSEXW cls{};
  cls.cbSize = sizeof cls;
  cls.lpfnWndProc = window_proc;
  cls.hInstance = instance;
  cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  cls.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
  cls.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                              GetSystemMetrics(SM_CYSMICON), 0));
  cls.hbrBackground = nullptr;
  app.icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, 256, 256, 0));
  cls.lpszClassName = kWindowClass;
  RegisterClassExW(&cls);
  const HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, kWindowClass, L"VOT", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                      CW_USEDEFAULT, CW_USEDEFAULT, 1140, 800, nullptr, nullptr, instance, nullptr);
  // Фоновая операция с аккаунтами не должна пережить окно при любом исходе.
  const auto stop_account_task = [] {
    app.account_cancel.cancel();
    if (app.account_thread.joinable()) app.account_thread.join();
  };
  if (!window) {
    stop_account_task();
    return 1;
  }
  app.observer.window = window;
  // Размер по умолчанию задан для 96 DPI; на других мониторах окно масштабируется.
  {
    RECT work{0, 0, 1920, 1080};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    SetWindowPos(window, nullptr, 0, 0, std::min(scale(1180), int(work.right - work.left)),
                 std::min(scale(880), int(work.bottom - work.top)), SWP_NOMOVE | SWP_NOZORDER);
  }
  // Прежнее положение окна, если оно всё ещё попадает на какой-нибудь монитор.
  if (settings.window.size() == 5 && settings.window[2] >= 600 && settings.window[3] >= 400) {
    RECT saved{settings.window[0], settings.window[1], settings.window[0] + settings.window[2],
               settings.window[1] + settings.window[3]};
    if (MonitorFromRect(&saved, MONITOR_DEFAULTTONULL)) {
      WINDOWPLACEMENT placement{};
      placement.length = sizeof placement;
      placement.showCmd = SW_HIDE;
      placement.rcNormalPosition = saved;
      SetWindowPlacement(window, &placement);
      if (settings.window[4] && show == SW_SHOWNORMAL) show = SW_SHOWMAXIMIZED;
    }
  }
  ShowWindow(window, show);
  UpdateWindow(window);

  MSG message;
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    if (IsDialogMessageW(window, &message)) continue;
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  app.batch.reset();
  app.dubbing.reset();
  stop_account_task();
  ui::release();
  Gdiplus::GdiplusShutdown(gdiplus_token);
  if (SUCCEEDED(com)) CoUninitialize();
  return int(message.wParam);
}
