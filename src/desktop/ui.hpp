// Оформление окна: светлая и тёмная палитры, значки, флаги и собственные элементы управления
// (кнопки, флажки, переключатели, списки выбора), которые одинаково выглядят в обеих темах.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <commctrl.h>
#include <objidl.h>

#include <algorithm>
#include <string>

// Заголовки GDI+ рассчитывают на макросы min и max, которые отключает NOMINMAX.
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>

namespace vot::ui {

struct Palette {
  bool dark = false;
  COLORREF background, surface, field, text, muted, faint;
  COLORREF ok, info, error, active;        // цвета состояний в списке
  COLORREF header, selection;              // заголовок списка и выбранная строка
  Gdiplus::Color border, field_border, track, card_border, shadow;
  Gdiplus::Color button, button_hot, button_down, button_off;
  Gdiplus::Color accent, accent_hot, accent_down, accent_off;
};

struct State {
  UINT dpi = 96;
  HFONT font = nullptr, bold = nullptr, title = nullptr, small_font = nullptr;
  int text_height = 16;
  Palette colors;
  HBRUSH surface = nullptr, field = nullptr, background = nullptr;
};
extern State state;

void set_theme(bool dark);            // палитра и кисти
void set_fonts(HWND window, UINT dpi);  // шрифты под масштаб монитора
void release();
int scale(int value);
Gdiplus::Color color(COLORREF value);
void rounded(Gdiplus::GraphicsPath& path, Gdiplus::RectF box, float radius);

enum class Icon {
  none, play, pause, resume, stop, file, folder, person, check, cross, trash, gear, key, sun, moon, copy, globe, pulse, refresh, broom
};
void draw_icon(Gdiplus::Graphics& graphics, Icon icon, Gdiplus::RectF box, Gdiplus::Color tint);
// Флаг страны для двухбуквенного кода языка. Неизвестный код — нейтральная плашка.
void draw_flag(Gdiplus::Graphics& graphics, const std::wstring& language, Gdiplus::RectF box);

// Кнопки создаются как BUTTON со стилем BS_OWNERDRAW; родитель передаёт WM_DRAWITEM в draw_button.
void make_button(HWND button, Icon icon = Icon::none, bool primary = false);
void set_icon(HWND button, Icon icon);
// Флажок и переключатель хранят состояние сами и отвечают на BM_GETCHECK и BM_SETCHECK, как обычные.
void make_check(HWND button);
void make_radio(HWND button);
void draw_button(const DRAWITEMSTRUCT& item);

// Список выбора: COMBOBOX со стилями CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS.
// С флагами данные элемента — код языка (см. language_data).
// bare — список лежит на фоне окна (шапка), а не на карточке, и выглядит как кнопка шапки.
void make_combo(HWND combo, bool flags = false, bool bare = false);
void fit_combo(HWND combo, int height);
void draw_combo_item(const DRAWITEMSTRUCT& item);
LPARAM language_data(const std::wstring& code);
std::wstring language_code(LPARAM data);

// Список файлов: цвета и собственный заголовок.
void make_list(HWND list);
void theme_list(HWND list);

void theme_frame(HWND window);  // тёмный или светлый заголовок окна
// Фон диалога и рамки вокруг его полей ввода. Вызывается из WM_PAINT диалога.
void paint_dialog(HWND dialog, HDC device);
// Ответ на WM_CTLCOLORSTATIC, WM_CTLCOLOREDIT, WM_CTLCOLORLISTBOX и WM_CTLCOLORBTN.
LRESULT control_color(UINT message, WPARAM wparam, LPARAM lparam, bool muted = false);
// Подсказка при наведении.
void add_tip(HWND owner, HWND control, const wchar_t* text);

}  // namespace vot::ui
