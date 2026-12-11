#include "ui.hpp"

#include <dwmapi.h>
#include <uxtheme.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace vot::ui {

State state;

namespace {

using Gdiplus::Color;
using Gdiplus::PointF;
using Gdiplus::RectF;

const wchar_t kKind[] = L"vot.kind", kChecked[] = L"vot.checked", kIcon[] = L"vot.icon", kPrimary[] = L"vot.primary",
              kHot[] = L"vot.hot", kFlags[] = L"vot.flags", kBare[] = L"vot.bare";
enum Kind : INT_PTR { kPush = 1, kCheck = 2, kRadio = 3 };

INT_PTR prop(HWND window, const wchar_t* name) { return reinterpret_cast<INT_PTR>(GetPropW(window, name)); }
void set_prop(HWND window, const wchar_t* name, INT_PTR value) {
  if (value) SetPropW(window, name, reinterpret_cast<HANDLE>(value));
  else RemovePropW(window, name);
}

Palette light_palette() {
  Palette p;
  p.dark = false;
  p.background = RGB(241, 244, 249);
  p.surface = RGB(255, 255, 255);
  p.field = RGB(255, 255, 255);
  p.text = RGB(31, 41, 55);
  p.muted = RGB(107, 114, 128);
  p.faint = RGB(160, 167, 180);
  p.ok = RGB(22, 135, 62);
  p.info = RGB(37, 99, 235);
  p.error = RGB(210, 48, 40);
  p.active = RGB(79, 91, 235);
  p.header = RGB(247, 248, 251);
  p.selection = RGB(226, 232, 255);
  p.border = Color(255, 221, 227, 236);
  p.field_border = Color(255, 205, 212, 224);
  p.track = Color(255, 229, 233, 241);
  p.card_border = Color(255, 230, 234, 241);
  p.shadow = Color(7, 30, 41, 82);
  p.button = Color(255, 255, 255, 255);
  p.button_hot = Color(255, 240, 243, 250);
  p.button_down = Color(255, 226, 231, 241);
  p.button_off = Color(255, 248, 249, 252);
  p.accent = Color(255, 79, 91, 235);
  p.accent_hot = Color(255, 66, 77, 214);
  p.accent_down = Color(255, 55, 64, 190);
  p.accent_off = Color(255, 190, 196, 240);
  return p;
}

Palette dark_palette() {
  Palette p;
  p.dark = true;
  p.background = RGB(17, 20, 28);
  p.surface = RGB(27, 31, 42);
  p.field = RGB(20, 23, 32);
  p.text = RGB(230, 233, 240);
  p.muted = RGB(152, 160, 176);
  p.faint = RGB(96, 104, 120);
  p.ok = RGB(74, 201, 120);
  p.info = RGB(110, 160, 255);
  p.error = RGB(255, 112, 102);
  p.active = RGB(150, 160, 255);
  p.header = RGB(33, 38, 51);
  p.selection = RGB(48, 56, 96);
  p.border = Color(255, 58, 65, 84);
  p.field_border = Color(255, 66, 74, 96);
  p.track = Color(255, 44, 50, 66);
  p.card_border = Color(255, 40, 46, 61);
  p.shadow = Color(20, 0, 0, 0);
  p.button = Color(255, 38, 44, 59);
  p.button_hot = Color(255, 48, 55, 74);
  p.button_down = Color(255, 32, 37, 50);
  p.button_off = Color(255, 31, 35, 47);
  p.accent = Color(255, 99, 110, 245);
  p.accent_hot = Color(255, 118, 128, 250);
  p.accent_down = Color(255, 84, 94, 220);
  p.accent_off = Color(255, 54, 60, 110);
  return p;
}

HFONT make_font(int points, int weight) {
  return CreateFontW(-MulDiv(points, int(state.dpi), 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

}  // namespace

int scale(int value) { return MulDiv(value, int(state.dpi), 96); }
Color color(COLORREF value) { return Color(255, GetRValue(value), GetGValue(value), GetBValue(value)); }

void set_theme(bool dark) {
  state.colors = dark ? dark_palette() : light_palette();
  for (HBRUSH* brush : {&state.surface, &state.field, &state.background})
    if (*brush) DeleteObject(*brush);
  state.surface = CreateSolidBrush(state.colors.surface);
  state.field = CreateSolidBrush(state.colors.field);
  state.background = CreateSolidBrush(state.colors.background);
}

void set_fonts(HWND window, UINT dpi) {
  state.dpi = dpi;
  for (HFONT* font : {&state.font, &state.bold, &state.title, &state.small_font})
    if (*font) DeleteObject(*font);
  state.font = make_font(10, FW_NORMAL);
  state.bold = make_font(10, FW_SEMIBOLD);
  state.title = make_font(15, FW_SEMIBOLD);
  state.small_font = make_font(9, FW_NORMAL);
  const HDC screen = GetDC(window);
  const HGDIOBJ previous = SelectObject(screen, state.font);
  TEXTMETRICW metrics{};
  GetTextMetricsW(screen, &metrics);
  state.text_height = metrics.tmHeight;
  SelectObject(screen, previous);
  ReleaseDC(window, screen);
}

void release() {
  for (HFONT* font : {&state.font, &state.bold, &state.title, &state.small_font})
    if (*font) DeleteObject(*font);
  for (HBRUSH* brush : {&state.surface, &state.field, &state.background})
    if (*brush) DeleteObject(*brush);
}

void rounded(Gdiplus::GraphicsPath& path, RectF r, float radius) {
  const float d = radius * 2;
  path.AddArc(r.X, r.Y, d, d, 180, 90);
  path.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
  path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
  path.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
  path.CloseFigure();
}

// ---------------------------------------------------------------------------------------------------------
// Значки. Рисуются в условной сетке 20x20 и растягиваются на заданный квадрат.

void draw_icon(Gdiplus::Graphics& graphics, Icon icon, RectF box, Color tint) {
  if (icon == Icon::none) return;
  const float unit = box.Width / 20.0f;
  const auto at = [&](float x, float y) { return PointF(box.X + x * unit, box.Y + y * unit); };
  Gdiplus::Pen pen(tint, std::max(1.2f, 1.6f * unit));
  pen.SetStartCap(Gdiplus::LineCapRound);
  pen.SetEndCap(Gdiplus::LineCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush brush(tint);
  const auto lines = [&](std::initializer_list<PointF> points, bool closed = false) {
    const std::vector<PointF> list(points);
    if (closed) graphics.DrawPolygon(&pen, list.data(), int(list.size()));
    else graphics.DrawLines(&pen, list.data(), int(list.size()));
  };
  const auto fill = [&](std::initializer_list<PointF> points) {
    const std::vector<PointF> list(points);
    Gdiplus::GraphicsPath path;
    path.AddPolygon(list.data(), int(list.size()));
    graphics.FillPath(&brush, &path);
    Gdiplus::Pen edge(tint, std::max(1.0f, 1.4f * unit));  // скругляет углы залитой фигуры
    edge.SetLineJoin(Gdiplus::LineJoinRound);
    graphics.DrawPath(&edge, &path);
  };
  const auto bar = [&](float x, float y, float w, float h) {
    Gdiplus::GraphicsPath path;
    rounded(path, RectF(box.X + x * unit, box.Y + y * unit, w * unit, h * unit), std::min(w, h) * unit * 0.3f);
    graphics.FillPath(&brush, &path);
  };
  const auto circle = [&](float cx, float cy, float r, bool filled = false) {
    const RectF area(box.X + (cx - r) * unit, box.Y + (cy - r) * unit, 2 * r * unit, 2 * r * unit);
    if (filled) graphics.FillEllipse(&brush, area);
    else graphics.DrawEllipse(&pen, area);
  };
  const auto rays = [&](float inner, float outer, int count, float width) {
    Gdiplus::Pen ray(tint, std::max(1.2f, width * unit));
    ray.SetStartCap(Gdiplus::LineCapRound);
    ray.SetEndCap(Gdiplus::LineCapRound);
    for (int i = 0; i < count; i++) {
      const float angle = 6.2831853f * float(i) / float(count);
      graphics.DrawLine(&ray, at(10 + inner * std::cos(angle), 10 + inner * std::sin(angle)),
                        at(10 + outer * std::cos(angle), 10 + outer * std::sin(angle)));
    }
  };
  switch (icon) {
    case Icon::play:
      fill({at(7, 4.5f), at(15.5f, 10), at(7, 15.5f)});
      break;
    case Icon::pause:
      bar(5, 4, 3.4f, 12);
      bar(11.6f, 4, 3.4f, 12);
      break;
    case Icon::resume:
      bar(4, 4.5f, 2.6f, 11);
      fill({at(9.5f, 5), at(16.5f, 10), at(9.5f, 15)});
      break;
    case Icon::stop:
      bar(5, 5, 10, 10);
      break;
    case Icon::file:
      lines({at(11.5f, 2.5f), at(5, 2.5f), at(5, 17.5f), at(15.5f, 17.5f), at(15.5f, 6.5f), at(11.5f, 2.5f), at(11.5f, 6.5f),
             at(15.5f, 6.5f)});
      fill({at(8.6f, 10), at(12.4f, 12.3f), at(8.6f, 14.6f)});
      break;
    case Icon::folder:
      lines({at(2.5f, 4.5f), at(8, 4.5f), at(9.8f, 6.8f), at(17.5f, 6.8f), at(17.5f, 16), at(2.5f, 16)}, true);
      break;
    case Icon::person: {
      circle(10, 6.6f, 3.3f);
      Gdiplus::GraphicsPath path;
      path.AddBezier(at(3.6f, 17.2f), at(4.2f, 10.6f), at(15.8f, 10.6f), at(16.4f, 17.2f));
      graphics.DrawPath(&pen, &path);
      break;
    }
    case Icon::check:
      lines({at(4, 10.5f), at(8.3f, 14.8f), at(16, 5.6f)});
      break;
    case Icon::cross:
      lines({at(5.2f, 5.2f), at(14.8f, 14.8f)});
      lines({at(14.8f, 5.2f), at(5.2f, 14.8f)});
      break;
    case Icon::trash:
      lines({at(3.5f, 5.5f), at(16.5f, 5.5f)});
      lines({at(8, 5.3f), at(8, 3.2f), at(12, 3.2f), at(12, 5.3f)});
      lines({at(5.2f, 5.7f), at(6, 17), at(14, 17), at(14.8f, 5.7f)});
      lines({at(8.6f, 8.8f), at(8.6f, 13.8f)});
      lines({at(11.4f, 8.8f), at(11.4f, 13.8f)});
      break;
    case Icon::broom:
      // Метла: черенок, обвязка и расходящийся веник.
      lines({at(16.2f, 3.6f), at(10.4f, 9.4f)});
      lines({at(8, 7.6f), at(12.2f, 11.8f)});
      lines({at(8, 7.6f), at(3.4f, 13.6f), at(6.6f, 16.6f), at(12.2f, 11.8f)});
      lines({at(6.3f, 11.6f), at(8.4f, 13.7f)});
      break;
    case Icon::gear:
      circle(10, 10, 2.4f);
      circle(10, 10, 5.3f);
      rays(6.4f, 7.9f, 8, 2.6f);
      break;
    case Icon::key:
      circle(6.8f, 6.8f, 3.4f);
      lines({at(9.3f, 9.3f), at(16.6f, 16.6f)});
      lines({at(13.2f, 13.2f), at(15.2f, 11.2f)});
      lines({at(16.2f, 16.2f), at(17.8f, 14.6f)});
      break;
    case Icon::sun:
      circle(10, 10, 3.5f);
      rays(6.2f, 8.2f, 8, 1.6f);
      break;
    case Icon::moon: {
      // Серп: большая окружность без пересечения со смещённой.
      const float cx = 9.2f, cy = 10.6f, r1 = 7.0f, ox = 13.4f, oy = 6.6f, r2 = 6.2f;
      const float dx = ox - cx, dy = oy - cy, d = std::sqrt(dx * dx + dy * dy);
      const float along = (r1 * r1 - r2 * r2 + d * d) / (2 * d), base = std::atan2(dy, dx), spread = std::acos(along / r1);
      const float degrees = 57.29578f;
      const float first = (base + spread) * degrees, sweep = 360 - 2 * spread * degrees;
      const PointF p1(cx + r1 * std::cos(base + spread), cy + r1 * std::sin(base + spread));
      const PointF p2(cx + r1 * std::cos(base - spread), cy + r1 * std::sin(base - spread));
      const float from = std::atan2(p2.Y - oy, p2.X - ox) * degrees, to = std::atan2(p1.Y - oy, p1.X - ox) * degrees;
      float back = std::fmod(to - from + 720.0f, 360.0f);
      if (std::cos((from + back / 2) / degrees - (base + 3.14159265f)) < 0) back -= 360;
      Gdiplus::GraphicsPath path;
      path.AddArc(box.X + (cx - r1) * unit, box.Y + (cy - r1) * unit, 2 * r1 * unit, 2 * r1 * unit, first, sweep);
      path.AddArc(box.X + (ox - r2) * unit, box.Y + (oy - r2) * unit, 2 * r2 * unit, 2 * r2 * unit, from, back);
      path.CloseFigure();
      graphics.DrawPath(&pen, &path);
      break;
    }
    case Icon::copy:
      lines({at(4, 6.5f), at(12.5f, 6.5f), at(12.5f, 17), at(4, 17)}, true);
      lines({at(7.5f, 6.3f), at(7.5f, 3), at(16, 3), at(16, 13.5f), at(12.7f, 13.5f)});
      break;
    case Icon::globe:
      circle(10, 10, 7.2f);
      graphics.DrawEllipse(&pen, RectF(box.X + 6.8f * unit, box.Y + 2.8f * unit, 6.4f * unit, 14.4f * unit));
      lines({at(2.8f, 10), at(17.2f, 10)});
      break;
    case Icon::pulse:
      lines({at(2.5f, 10.5f), at(6.2f, 10.5f), at(8.4f, 4.8f), at(11.6f, 15.6f), at(13.6f, 10.5f), at(17.5f, 10.5f)});
      break;
    case Icon::refresh: {
      Gdiplus::GraphicsPath path;
      path.AddArc(box.X + 3.6f * unit, box.Y + 3.6f * unit, 12.8f * unit, 12.8f * unit, -50, 290);
      graphics.DrawPath(&pen, &path);
      lines({at(13.2f, 2.4f), at(14.4f, 5.6f), at(11, 6.4f)});
      break;
    }
    case Icon::none:
      break;
  }
}

// ---------------------------------------------------------------------------------------------------------
// Флаги. Упрощённые, но узнаваемые в размере строки списка.

void draw_flag(Gdiplus::Graphics& graphics, const std::wstring& language, RectF box) {
  const Gdiplus::GraphicsState saved = graphics.Save();
  Gdiplus::GraphicsPath outline;
  rounded(outline, box, std::max(1.5f, box.Height * 0.14f));
  graphics.SetClip(&outline);
  const auto rgb = [](int r, int g, int b) { return Color(255, BYTE(r), BYTE(g), BYTE(b)); };
  const auto rect = [&](Color c, float x, float y, float w, float h) {
    Gdiplus::SolidBrush brush(c);
    // Небольшой запас закрывает щели между полосами при сглаживании.
    graphics.FillRectangle(&brush, RectF(box.X + x * box.Width - 0.5f, box.Y + y * box.Height - 0.5f, w * box.Width + 1.0f,
                                         h * box.Height + 1.0f));
  };
  const auto horizontal = [&](std::initializer_list<Color> colors) {
    float y = 0;
    for (const Color& c : colors) {
      rect(c, 0, y, 1, 1.0f / float(colors.size()));
      y += 1.0f / float(colors.size());
    }
  };
  const auto vertical = [&](std::initializer_list<Color> colors) {
    float x = 0;
    for (const Color& c : colors) {
      rect(c, x, 0, 1.0f / float(colors.size()), 1);
      x += 1.0f / float(colors.size());
    }
  };
  const auto disc = [&](Color c, float cx, float cy, float r) {  // радиус в долях высоты
    Gdiplus::SolidBrush brush(c);
    graphics.FillEllipse(&brush, RectF(box.X + cx * box.Width - r * box.Height, box.Y + (cy - r) * box.Height, 2 * r * box.Height,
                                       2 * r * box.Height));
  };
  const auto star = [&](Color c, float cx, float cy, float r) {
    PointF points[10];
    for (int i = 0; i < 10; i++) {
      const float angle = -1.5707963f + 0.6283185f * float(i), radius = (i % 2 ? 0.4f : 1.0f) * r * box.Height;
      points[i] = PointF(box.X + cx * box.Width + radius * std::cos(angle), box.Y + cy * box.Height + radius * std::sin(angle));
    }
    Gdiplus::SolidBrush brush(c);
    graphics.FillPolygon(&brush, points, 10);
  };
  const auto line = [&](Color c, float x1, float y1, float x2, float y2, float width) {
    Gdiplus::Pen pen(c, width * box.Height);
    graphics.DrawLine(&pen, PointF(box.X + x1 * box.Width, box.Y + y1 * box.Height),
                      PointF(box.X + x2 * box.Width, box.Y + y2 * box.Height));
  };
  const Color white = rgb(255, 255, 255);
  if (language == L"ru") {
    horizontal({white, rgb(0, 57, 166), rgb(213, 43, 30)});
  } else if (language == L"en") {
    rect(rgb(1, 33, 105), 0, 0, 1, 1);
    line(white, 0, 0, 1, 1, 0.22f);
    line(white, 0, 1, 1, 0, 0.22f);
    line(rgb(200, 16, 46), 0, 0, 1, 1, 0.08f);
    line(rgb(200, 16, 46), 0, 1, 1, 0, 0.08f);
    line(white, 0.5f, 0, 0.5f, 1, 0.34f);
    line(white, 0, 0.5f, 1, 0.5f, 0.34f);
    line(rgb(200, 16, 46), 0.5f, 0, 0.5f, 1, 0.2f);
    line(rgb(200, 16, 46), 0, 0.5f, 1, 0.5f, 0.2f);
  } else if (language == L"de") {
    horizontal({rgb(0, 0, 0), rgb(221, 0, 0), rgb(255, 206, 0)});
  } else if (language == L"fr") {
    vertical({rgb(0, 85, 164), white, rgb(239, 65, 53)});
  } else if (language == L"it") {
    vertical({rgb(0, 146, 70), white, rgb(206, 43, 55)});
  } else if (language == L"es") {
    rect(rgb(170, 21, 27), 0, 0, 1, 1);
    rect(rgb(241, 191, 0), 0, 0.25f, 1, 0.5f);
  } else if (language == L"zh") {
    rect(rgb(222, 41, 16), 0, 0, 1, 1);
    star(rgb(255, 222, 0), 0.2f, 0.3f, 0.2f);
    for (const auto& [x, y] : {std::pair(0.4f, 0.12f), std::pair(0.47f, 0.27f), std::pair(0.47f, 0.45f), std::pair(0.4f, 0.6f)})
      star(rgb(255, 222, 0), x, y, 0.07f);
  } else if (language == L"ja") {
    rect(white, 0, 0, 1, 1);
    disc(rgb(188, 0, 45), 0.5f, 0.5f, 0.3f);
  } else if (language == L"ko") {
    rect(white, 0, 0, 1, 1);
    disc(rgb(0, 71, 160), 0.5f, 0.5f, 0.27f);
    {
      Gdiplus::SolidBrush red(rgb(205, 46, 58));
      const float r = 0.27f * box.Height;
      graphics.FillPie(&red, RectF(box.X + 0.5f * box.Width - r, box.Y + 0.5f * box.Height - r, 2 * r, 2 * r), 180, 180);
    }
    for (const auto& [x, y] : {std::pair(0.16f, 0.2f), std::pair(0.84f, 0.2f), std::pair(0.16f, 0.8f), std::pair(0.84f, 0.8f)})
      line(rgb(30, 30, 30), x - 0.07f, y, x + 0.07f, y, 0.12f);
  } else if (language == L"ar") {
    rect(rgb(0, 108, 53), 0, 0, 1, 1);
    line(white, 0.25f, 0.42f, 0.75f, 0.42f, 0.16f);
    line(white, 0.3f, 0.7f, 0.7f, 0.7f, 0.07f);
  } else if (language == L"kk") {
    rect(rgb(0, 175, 202), 0, 0, 1, 1);
    disc(rgb(254, 197, 12), 0.5f, 0.45f, 0.2f);
    line(rgb(254, 197, 12), 0.34f, 0.78f, 0.66f, 0.78f, 0.07f);
  } else if (language == L"uk") {
    horizontal({rgb(0, 87, 183), rgb(255, 215, 0)});
  } else if (language == L"pt") {
    rect(rgb(255, 0, 0), 0, 0, 1, 1);
    rect(rgb(0, 102, 0), 0, 0, 0.4f, 1);
    disc(rgb(255, 221, 0), 0.4f, 0.5f, 0.2f);
  } else if (language == L"tr") {
    rect(rgb(227, 10, 23), 0, 0, 1, 1);
    disc(white, 0.38f, 0.5f, 0.26f);
    disc(rgb(227, 10, 23), 0.43f, 0.5f, 0.2f);
    star(white, 0.6f, 0.5f, 0.11f);
  } else if (language == L"hi") {
    horizontal({rgb(255, 153, 51), white, rgb(19, 136, 8)});
    disc(rgb(0, 0, 128), 0.5f, 0.5f, 0.11f);
  } else if (language == L"vi") {
    rect(rgb(218, 37, 29), 0, 0, 1, 1);
    star(rgb(255, 255, 0), 0.5f, 0.52f, 0.28f);
  } else if (language == L"id") {
    horizontal({rgb(206, 17, 38), white});
  } else if (language == L"pl") {
    horizontal({white, rgb(220, 20, 60)});
  } else if (language == L"fa") {
    horizontal({rgb(35, 159, 64), white, rgb(218, 0, 0)});
  } else if (language == L"bn") {
    rect(rgb(0, 106, 78), 0, 0, 1, 1);
    disc(rgb(244, 42, 65), 0.45f, 0.5f, 0.3f);
  } else if (language == L"ur") {
    rect(rgb(1, 65, 28), 0, 0, 1, 1);
    rect(white, 0, 0, 0.25f, 1);
    disc(white, 0.62f, 0.5f, 0.28f);
    disc(rgb(1, 65, 28), 0.67f, 0.45f, 0.24f);
    star(white, 0.72f, 0.4f, 0.1f);
  } else {
    rect(color(state.colors.muted), 0, 0, 1, 1);
  }
  graphics.Restore(saved);
  Gdiplus::Pen edge(Color(70, 120, 128, 140), 1.0f);
  graphics.DrawPath(&edge, &outline);
}

// ---------------------------------------------------------------------------------------------------------
// Кнопки, флажки, переключатели.

namespace {

void toggle(HWND button) {
  const INT_PTR kind = prop(button, kKind);
  if (kind == kCheck) {
    set_prop(button, kChecked, prop(button, kChecked) ? 0 : 1);
  } else if (kind == kRadio) {
    // Переключатели одного окна образуют одну группу.
    EnumChildWindows(
        GetParent(button),
        [](HWND child, LPARAM chosen) -> BOOL {
          if (prop(child, kKind) == kRadio) {
            set_prop(child, kChecked, child == reinterpret_cast<HWND>(chosen) ? 1 : 0);
            InvalidateRect(child, nullptr, FALSE);
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(button));
  }
  InvalidateRect(button, nullptr, FALSE);
}

LRESULT CALLBACK button_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
  switch (message) {
    case WM_MOUSEMOVE:
      if (!prop(window, kHot)) {
        set_prop(window, kHot, 1);
        TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
        InvalidateRect(window, nullptr, FALSE);
      }
      break;
    case WM_MOUSELEAVE:
      set_prop(window, kHot, 0);
      InvalidateRect(window, nullptr, FALSE);
      break;
    case BM_GETCHECK:
      if (prop(window, kKind) != kPush) return prop(window, kChecked) ? BST_CHECKED : BST_UNCHECKED;
      break;
    case BM_SETCHECK:
      if (prop(window, kKind) != kPush) {
        set_prop(window, kChecked, wparam == BST_CHECKED ? 1 : 0);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
      }
      break;
    case WM_LBUTTONUP:
      // Состояние меняется до того, как родитель получит BN_CLICKED.
      if (prop(window, kKind) != kPush && (DefSubclassProc(window, BM_GETSTATE, 0, 0) & BST_PUSHED)) {
        RECT client;
        GetClientRect(window, &client);
        const POINT point{short(LOWORD(lparam)), short(HIWORD(lparam))};
        if (PtInRect(&client, point)) toggle(window);
      }
      break;
    case WM_KEYUP:
      if (wparam == VK_SPACE && prop(window, kKind) != kPush && (DefSubclassProc(window, BM_GETSTATE, 0, 0) & BST_PUSHED))
        toggle(window);
      break;
    case WM_ERASEBKGND:
      return 1;
    case WM_NCDESTROY:
      for (const wchar_t* name : {kKind, kChecked, kIcon, kPrimary, kHot}) RemovePropW(window, name);
      RemoveWindowSubclass(window, button_proc, 1);
      break;
  }
  return DefSubclassProc(window, message, wparam, lparam);
}

void make(HWND button, Kind kind, Icon icon, bool primary) {
  set_prop(button, kKind, kind);
  set_prop(button, kIcon, INT_PTR(icon));
  set_prop(button, kPrimary, primary ? 1 : 0);
  SetWindowSubclass(button, button_proc, 1, 0);
}

void draw_toggle(const DRAWITEMSTRUCT& item, bool radio) {
  const Palette& c = state.colors;
  const bool disabled = (item.itemState & ODS_DISABLED) != 0, on = prop(item.hwndItem, kChecked) != 0;
  const bool hot = prop(item.hwndItem, kHot) != 0, pressed = (item.itemState & ODS_SELECTED) != 0;
  const bool focused = (item.itemState & ODS_FOCUS) != 0 && !(item.itemState & ODS_NOFOCUSRECT);
  FillRect(item.hDC, &item.rcItem, state.surface);
  const int size = scale(18), top = item.rcItem.top + (item.rcItem.bottom - item.rcItem.top - size) / 2;
  {
    Gdiplus::Graphics graphics(item.hDC);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    const RectF box(float(item.rcItem.left) + 1.0f, float(top), float(size) - 1.0f, float(size) - 1.0f);
    Gdiplus::GraphicsPath path;
    if (radio) path.AddEllipse(box);
    else rounded(path, box, float(scale(5)));
    const Color fill = on ? (disabled ? c.accent_off : pressed ? c.accent_down : hot ? c.accent_hot : c.accent)
                          : (disabled ? c.button_off : pressed ? c.button_down : color(c.field));
    Gdiplus::SolidBrush brush(fill);
    graphics.FillPath(&brush, &path);
    if (!on || focused) {
      Gdiplus::Pen pen(focused || (hot && !disabled) ? c.accent : c.field_border, focused ? 2.0f : 1.2f);
      graphics.DrawPath(&pen, &path);
    }
    if (on && radio) {
      Gdiplus::SolidBrush dot(Color(255, 255, 255, 255));
      RectF inner = box;
      inner.Inflate(-box.Width * 0.3f, -box.Height * 0.3f);
      graphics.FillEllipse(&dot, inner);
    } else if (on) {
      RectF mark = box;
      mark.Inflate(-box.Width * 0.12f, -box.Height * 0.12f);
      draw_icon(graphics, Icon::check, mark, Color(255, 255, 255, 255));
    }
  }
  wchar_t caption[200] = L"";
  GetWindowTextW(item.hwndItem, caption, 200);
  SetBkMode(item.hDC, TRANSPARENT);
  SetTextColor(item.hDC, disabled ? c.faint : c.text);
  const HGDIOBJ previous = SelectObject(item.hDC, state.font);
  RECT text = item.rcItem;
  text.left += size + scale(9);
  DrawTextW(item.hDC, caption, -1, &text, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
  SelectObject(item.hDC, previous);
}

}  // namespace

void make_button(HWND button, Icon icon, bool primary) { make(button, kPush, icon, primary); }
void make_check(HWND button) { make(button, kCheck, Icon::none, false); }
void make_radio(HWND button) { make(button, kRadio, Icon::none, false); }
void set_icon(HWND button, Icon icon) {
  set_prop(button, kIcon, INT_PTR(icon));
  InvalidateRect(button, nullptr, FALSE);
}

void draw_button(const DRAWITEMSTRUCT& item) {
  const INT_PTR kind = prop(item.hwndItem, kKind);
  if (kind == kCheck || kind == kRadio) {
    draw_toggle(item, kind == kRadio);
    return;
  }
  const Palette& c = state.colors;
  const bool primary = prop(item.hwndItem, kPrimary) != 0;
  const bool disabled = (item.itemState & ODS_DISABLED) != 0, pressed = (item.itemState & ODS_SELECTED) != 0;
  const bool hot = prop(item.hwndItem, kHot) != 0;
  const bool focused = (item.itemState & ODS_FOCUS) != 0 && !(item.itemState & ODS_NOFOCUSRECT);
  const Icon icon = Icon(prop(item.hwndItem, kIcon));
  // Кнопка в шапке окна лежит на фоне окна, остальные — на карточке.
  const bool bare = (GetWindowLongPtrW(item.hwndItem, GWL_STYLE) & BS_FLAT) != 0;
  FillRect(item.hDC, &item.rcItem, bare ? state.background : state.surface);
  wchar_t caption[128] = L"";
  GetWindowTextW(item.hwndItem, caption, 128);
  const COLORREF ink = primary ? RGB(255, 255, 255) : disabled ? c.faint : c.text;
  const HGDIOBJ previous = SelectObject(item.hDC, primary ? state.bold : state.font);
  SIZE extent{};
  GetTextExtentPoint32W(item.hDC, caption, int(wcslen(caption)), &extent);
  const int icon_size = icon == Icon::none ? 0 : scale(18), gap = icon_size && caption[0] ? scale(7) : 0;
  const int width = item.rcItem.right - item.rcItem.left, height = item.rcItem.bottom - item.rcItem.top;
  const int content = std::min(width - scale(8), icon_size + gap + int(extent.cx));
  const int start = item.rcItem.left + (width - content) / 2;
  {
    Gdiplus::Graphics graphics(item.hDC);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    // Отступ в один пиксель оставляет место для сглаженной рамки со всех сторон.
    const RectF box(float(item.rcItem.left) + 1.0f, float(item.rcItem.top) + 1.0f, float(width) - 2.5f, float(height) - 2.5f);
    Gdiplus::GraphicsPath path;
    rounded(path, box, float(scale(7)));
    const Color fill = primary ? (disabled ? c.accent_off : pressed ? c.accent_down : hot ? c.accent_hot : c.accent)
                               : (disabled ? c.button_off : pressed ? c.button_down : hot ? c.button_hot : c.button);
    Gdiplus::SolidBrush brush(fill);
    graphics.FillPath(&brush, &path);
    if (!primary || focused) {
      Gdiplus::Pen pen(focused ? c.accent : c.border, focused ? 2.0f : 1.0f);
      graphics.DrawPath(&pen, &path);
    }
    if (icon_size)
      draw_icon(graphics, icon, RectF(float(start), float(item.rcItem.top) + float(height - icon_size) / 2.0f, float(icon_size),
                                      float(icon_size)),
                primary && disabled ? Color(255, 235, 238, 255) : color(ink));
  }
  SetBkMode(item.hDC, TRANSPARENT);
  SetTextColor(item.hDC, ink);
  RECT text{start + icon_size + gap, item.rcItem.top, item.rcItem.right - scale(4), item.rcItem.bottom};
  DrawTextW(item.hDC, caption, -1, &text, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
  SelectObject(item.hDC, previous);
}

// ---------------------------------------------------------------------------------------------------------
// Список выбора.

LPARAM language_data(const std::wstring& code) {
  return code.size() == 2 ? LPARAM(code[0]) | LPARAM(code[1]) << 16 : 0;
}
std::wstring language_code(LPARAM data) {
  if (!data) return {};
  return std::wstring{wchar_t(data & 0xffff), wchar_t((data >> 16) & 0xffff)};
}

namespace {

RECT combo_content(HWND combo) {
  RECT client;
  GetClientRect(combo, &client);
  return {client.left + scale(9), client.top + scale(3), client.right - scale(26), client.bottom - scale(3)};
}

void draw_combo_content(HWND combo, HDC device, RECT area, int index, bool selected, bool disabled, bool face) {
  const Palette& c = state.colors;
  if (!face) {
    const HBRUSH back = CreateSolidBrush(selected ? c.selection : c.field);
    FillRect(device, &area, back);
    DeleteObject(back);
    area.left += scale(8);
    area.right -= scale(6);
  }
  if (index < 0) return;
  const int length = int(SendMessageW(combo, CB_GETLBTEXTLEN, WPARAM(index), 0));
  if (length < 0) return;
  std::wstring text(size_t(length) + 1, L'\0');
  text.resize(size_t(std::max<LRESULT>(0, SendMessageW(combo, CB_GETLBTEXT, WPARAM(index), reinterpret_cast<LPARAM>(text.data())))));
  if (prop(combo, kFlags)) {
    const std::wstring code = language_code(SendMessageW(combo, CB_GETITEMDATA, WPARAM(index), 0));
    const int height = std::min(scale(14), int(area.bottom - area.top) - scale(4)), width = height * 3 / 2;
    Gdiplus::Graphics graphics(device);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    draw_flag(graphics, code, RectF(float(area.left), float(area.top) + float(area.bottom - area.top - height) / 2.0f, float(width),
                                    float(height)));
    area.left += width + scale(8);
  }
  SetBkMode(device, TRANSPARENT);
  SetTextColor(device, disabled ? c.faint : c.text);
  const HGDIOBJ previous = SelectObject(device, state.font);
  DrawTextW(device, text.c_str(), -1, &area, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
  SelectObject(device, previous);
}

void paint_combo(HWND combo, HDC device) {
  const Palette& c = state.colors;
  RECT client;
  GetClientRect(combo, &client);
  const bool disabled = !IsWindowEnabled(combo), focused = GetFocus() == combo, bare = prop(combo, kBare) != 0;
  FillRect(device, &client, bare ? state.background : state.surface);
  {
    Gdiplus::Graphics graphics(device);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    const RectF box(0.5f, 0.5f, float(client.right) - 1.5f, float(client.bottom) - 1.5f);
    Gdiplus::GraphicsPath path;
    rounded(path, box, float(scale(6)));
    Gdiplus::SolidBrush fill(disabled ? c.button_off : bare ? c.button : color(c.field));
    graphics.FillPath(&fill, &path);
    Gdiplus::Pen pen(focused ? c.accent : bare ? c.border : c.field_border, focused ? 2.0f : 1.0f);
    graphics.DrawPath(&pen, &path);
    // Стрелка раскрытия.
    Gdiplus::Pen arrow(color(disabled ? c.faint : c.muted), std::max(1.4f, float(scale(16)) / 10.0f));
    arrow.SetStartCap(Gdiplus::LineCapRound);
    arrow.SetEndCap(Gdiplus::LineCapRound);
    arrow.SetLineJoin(Gdiplus::LineJoinRound);
    const float x = float(client.right - scale(17)), y = float(client.bottom) / 2.0f - float(scale(2)), s = float(scale(4));
    const PointF points[] = {PointF(x - s, y), PointF(x, y + s), PointF(x + s, y)};
    graphics.DrawLines(&arrow, points, 3);
  }
  draw_combo_content(combo, device, combo_content(combo), int(SendMessageW(combo, CB_GETCURSEL, 0, 0)), false, disabled, true);
}

LRESULT CALLBACK combo_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
  switch (message) {
    case WM_PAINT: {
      PAINTSTRUCT paint;
      const HDC device = BeginPaint(window, &paint);
      paint_combo(window, device);
      EndPaint(window, &paint);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ENABLE:
    case CB_SETCURSEL: {
      const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
      InvalidateRect(window, nullptr, FALSE);
      return result;
    }
    case WM_NCDESTROY:
      RemovePropW(window, kFlags);
      RemovePropW(window, kBare);
      RemoveWindowSubclass(window, combo_proc, 1);
      break;
  }
  return DefSubclassProc(window, message, wparam, lparam);
}

}  // namespace

void make_combo(HWND combo, bool flags, bool bare) {
  set_prop(combo, kFlags, flags ? 1 : 0);
  set_prop(combo, kBare, bare ? 1 : 0);
  SetWindowSubclass(combo, combo_proc, 1, 0);
  SetWindowTheme(combo, L"", L"");  // рамку и стрелку рисует paint_combo, а не тема системы
}

void fit_combo(HWND combo, int height) {
  SendMessageW(combo, CB_SETITEMHEIGHT, WPARAM(-1), height - 6);
  RECT rect;
  GetWindowRect(combo, &rect);
  const int actual = rect.bottom - rect.top;
  if (actual != height) SendMessageW(combo, CB_SETITEMHEIGHT, WPARAM(-1), height - 6 - (actual - height));
  SendMessageW(combo, CB_SETITEMHEIGHT, 0, scale(28));
}

void draw_combo_item(const DRAWITEMSTRUCT& item) {
  const bool disabled = (item.itemState & ODS_DISABLED) != 0;
  if (item.itemState & ODS_COMBOBOXEDIT) {
    // Система просит перерисовать только выбранное значение: рисуем его так же, как paint_combo.
    RECT area = combo_content(item.hwndItem);
    const Color& face = state.colors.button;
    const HBRUSH back = CreateSolidBrush(disabled ? RGB(state.colors.button_off.GetR(), state.colors.button_off.GetG(),
                                                        state.colors.button_off.GetB())
                                         : prop(item.hwndItem, kBare) ? RGB(face.GetR(), face.GetG(), face.GetB())
                                                                      : state.colors.field);
    FillRect(item.hDC, &area, back);
    DeleteObject(back);
    draw_combo_content(item.hwndItem, item.hDC, area, int(SendMessageW(item.hwndItem, CB_GETCURSEL, 0, 0)), false, disabled, true);
    return;
  }
  draw_combo_content(item.hwndItem, item.hDC, item.rcItem, int(item.itemID), (item.itemState & ODS_SELECTED) != 0, disabled, false);
}

// ---------------------------------------------------------------------------------------------------------
// Список файлов.

namespace {

LRESULT CALLBACK header_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
  if (message == WM_ERASEBKGND) return 1;
  if (message == WM_PAINT) {
    const Palette& c = state.colors;
    PAINTSTRUCT paint;
    const HDC device = BeginPaint(window, &paint);
    RECT client;
    GetClientRect(window, &client);
    const HBRUSH back = CreateSolidBrush(c.header);
    FillRect(device, &client, back);
    DeleteObject(back);
    SetBkMode(device, TRANSPARENT);
    SetTextColor(device, c.muted);
    const HGDIOBJ previous = SelectObject(device, state.font);
    const HPEN pen = CreatePen(PS_SOLID, 1, RGB(c.border.GetR(), c.border.GetG(), c.border.GetB()));
    const HGDIOBJ old_pen = SelectObject(device, pen);
    const int count = Header_GetItemCount(window);
    for (int i = 0; i < count; i++) {
      RECT rect;
      Header_GetItemRect(window, i, &rect);
      wchar_t text[64] = L"";
      HDITEMW item{};
      item.mask = HDI_TEXT;
      item.pszText = text;
      item.cchTextMax = 64;
      Header_GetItem(window, i, &item);
      RECT label{rect.left + scale(8), rect.top, rect.right - scale(6), rect.bottom};
      DrawTextW(device, text, -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
      if (i + 1 < count) {
        MoveToEx(device, rect.right - 1, rect.top + scale(6), nullptr);
        LineTo(device, rect.right - 1, rect.bottom - scale(6));
      }
    }
    MoveToEx(device, client.left, client.bottom - 1, nullptr);
    LineTo(device, client.right, client.bottom - 1);
    SelectObject(device, old_pen);
    DeleteObject(pen);
    SelectObject(device, previous);
    EndPaint(window, &paint);
    return 0;
  }
  if (message == WM_NCDESTROY) RemoveWindowSubclass(window, header_proc, 1);
  return DefSubclassProc(window, message, wparam, lparam);
}

}  // namespace

void make_list(HWND list) {
  SetWindowSubclass(ListView_GetHeader(list), header_proc, 1, 0);
  theme_list(list);
}

void theme_list(HWND list) {
  const Palette& c = state.colors;
  SetWindowTheme(list, c.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
  ListView_SetBkColor(list, c.field);
  ListView_SetTextBkColor(list, c.field);
  ListView_SetTextColor(list, c.text);
  InvalidateRect(ListView_GetHeader(list), nullptr, TRUE);
  InvalidateRect(list, nullptr, TRUE);
}

void theme_frame(HWND window) {
  const Palette& c = state.colors;
  const BOOL dark = c.dark ? TRUE : FALSE;
  // 20 — DWMWA_USE_IMMERSIVE_DARK_MODE; на сборках Windows 10 до 2004 тот же признак имел номер 19.
  if (FAILED(DwmSetWindowAttribute(window, 20, &dark, sizeof dark))) DwmSetWindowAttribute(window, 19, &dark, sizeof dark);
  // Windows 11: цвет заголовка, его текста и рамки задаётся явно и меняется сразу (35, 36, 34 —
  // DWMWA_CAPTION_COLOR, DWMWA_TEXT_COLOR, DWMWA_BORDER_COLOR). Прежние системы эти признаки не знают и отвечают отказом.
  const COLORREF caption = c.background, text = c.text;
  DwmSetWindowAttribute(window, 35, &caption, sizeof caption);
  DwmSetWindowAttribute(window, 36, &text, sizeof text);
  DwmSetWindowAttribute(window, 34, &caption, sizeof caption);
  if (!IsWindowVisible(window)) return;
  // Windows 10 перекрашивает заголовок только при смене активности окна. Без этого после смены темы он
  // оставался прежнего цвета, пока окно не теряло и не получало активность, например после окна настроек.
  // Активность окна при этом не меняется: заголовок рисуется как у неактивного и сразу снова как положено.
  const bool active = GetForegroundWindow() == window;
  SendMessageW(window, WM_NCACTIVATE, active ? FALSE : TRUE, 0);
  SendMessageW(window, WM_NCACTIVATE, active ? TRUE : FALSE, 0);
  SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  RedrawWindow(window, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
}

void paint_dialog(HWND dialog, HDC device) {
  const Palette& c = state.colors;
  RECT client;
  GetClientRect(dialog, &client);
  FillRect(device, &client, state.surface);
  Gdiplus::Graphics graphics(device);
  graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  struct Context {
    HWND dialog;
    Gdiplus::Graphics* graphics;
  } context{dialog, &graphics};
  EnumChildWindows(
      dialog,
      [](HWND child, LPARAM data) -> BOOL {
        const auto* context = reinterpret_cast<Context*>(data);
        wchar_t name[16] = L"";
        GetClassNameW(child, name, 16);
        if (_wcsicmp(name, L"Edit") != 0 || !IsWindowVisible(child)) return TRUE;
        RECT rect;
        GetWindowRect(child, &rect);
        MapWindowPoints(nullptr, context->dialog, reinterpret_cast<POINT*>(&rect), 2);
        InflateRect(&rect, scale(9), scale(6));
        const Palette& colors = state.colors;
        const bool focused = GetFocus() == child, enabled = IsWindowEnabled(child) != FALSE;
        const RectF box(float(rect.left) + 0.5f, float(rect.top) + 0.5f, float(rect.right - rect.left) - 1.0f,
                        float(rect.bottom - rect.top) - 1.0f);
        Gdiplus::GraphicsPath path;
        rounded(path, box, float(scale(6)));
        Gdiplus::SolidBrush fill(enabled ? color(colors.field) : colors.button_off);
        context->graphics->FillPath(&fill, &path);
        Gdiplus::Pen pen(focused ? colors.accent : colors.field_border, focused ? 2.0f : 1.0f);
        context->graphics->DrawPath(&pen, &path);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&context));
  (void)c;
}

LRESULT control_color(UINT message, WPARAM wparam, LPARAM lparam, bool muted) {
  const Palette& c = state.colors;
  const HDC device = reinterpret_cast<HDC>(wparam);
  const HWND control = reinterpret_cast<HWND>(lparam);
  if (message == WM_CTLCOLOREDIT || message == WM_CTLCOLORLISTBOX) {
    if (!IsWindowEnabled(control)) {  // недоступный список выбора
      SetBkColor(device, c.field);
      SetTextColor(device, c.faint);
      return reinterpret_cast<LRESULT>(state.field);
    }
    SetBkColor(device, c.field);
    SetTextColor(device, c.text);
    return reinterpret_cast<LRESULT>(state.field);
  }
  wchar_t name[16] = L"";
  GetClassNameW(control, name, 16);
  if (_wcsicmp(name, L"ComboBox") == 0) {  // система закрашивает место выбранного значения перед его отрисовкой
    SetBkColor(device, c.field);
    return reinterpret_cast<LRESULT>(state.field);
  }
  if (_wcsicmp(name, L"Edit") == 0) {  // поле только для чтения или недоступное
    const bool enabled = IsWindowEnabled(control) != FALSE;
    static HBRUSH off = nullptr;
    static COLORREF off_color = 0;
    const COLORREF wanted = RGB(c.button_off.GetR(), c.button_off.GetG(), c.button_off.GetB());
    if (!off || off_color != wanted) {
      if (off) DeleteObject(off);
      off = CreateSolidBrush(wanted);
      off_color = wanted;
    }
    SetBkColor(device, enabled ? c.field : wanted);
    SetTextColor(device, enabled ? c.text : c.faint);
    return reinterpret_cast<LRESULT>(enabled ? state.field : off);
  }
  SetBkColor(device, c.surface);
  SetTextColor(device, muted || !IsWindowEnabled(control) ? c.muted : c.text);
  return reinterpret_cast<LRESULT>(state.surface);
}

void add_tip(HWND owner, HWND control, const wchar_t* text) {
  static HWND tips = nullptr;
  static HWND tips_owner = nullptr;
  if (!tips || tips_owner != owner || !IsWindow(tips)) {
    tips = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                           CW_USEDEFAULT, CW_USEDEFAULT, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    tips_owner = owner;
    SendMessageW(tips, TTM_SETMAXTIPWIDTH, 0, scale(360));
  }
  TOOLINFOW info{};
  info.cbSize = sizeof info;
  info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
  info.hwnd = owner;
  info.uId = reinterpret_cast<UINT_PTR>(control);
  info.lpszText = const_cast<wchar_t*>(text);
  SendMessageW(tips, TTM_DELTOOL, 0, reinterpret_cast<LPARAM>(&info));
  SendMessageW(tips, TTM_ADDTOOL, 0, reinterpret_cast<LPARAM>(&info));
}

}  // namespace vot::ui
