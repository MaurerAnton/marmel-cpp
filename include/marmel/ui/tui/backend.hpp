// SPDX-License-Identifier: AGPL-3.0-only
// Ratatui-equivalent C++20 terminal rendering primitives: Color, Style, Span, Line,
// Rect, Constraint/Layout solver, Cell Buffer, POSIX termios AnsiTerminal, and
// deterministic headless TestBackend for CI TUI verification.
// Rust origin: crossterm + ratatui layer used by src/ui/tui/*.rs.
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace marmel::ui::tui {

enum class ColorKind : std::uint8_t {
    Reset,
    Black,
    Red,
    Green,
    Yellow,
    Blue,
    Magenta,
    Cyan,
    Gray,
    DarkGray,
    LightRed,
    LightGreen,
    LightYellow,
    LightBlue,
    LightMagenta,
    LightCyan,
    White,
    Indexed,
    Rgb,
};

struct Color {
    ColorKind kind = ColorKind::Reset;
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;

    static constexpr Color reset() { return {ColorKind::Reset, 0, 0, 0}; }
    static constexpr Color black() { return {ColorKind::Black, 0, 0, 0}; }
    static constexpr Color red() { return {ColorKind::Red, 0, 0, 0}; }
    static constexpr Color green() { return {ColorKind::Green, 0, 0, 0}; }
    static constexpr Color yellow() { return {ColorKind::Yellow, 0, 0, 0}; }
    static constexpr Color blue() { return {ColorKind::Blue, 0, 0, 0}; }
    static constexpr Color magenta() { return {ColorKind::Magenta, 0, 0, 0}; }
    static constexpr Color cyan() { return {ColorKind::Cyan, 0, 0, 0}; }
    static constexpr Color gray() { return {ColorKind::Gray, 0, 0, 0}; }
    static constexpr Color dark_gray() { return {ColorKind::DarkGray, 0, 0, 0}; }
    static constexpr Color light_red() { return {ColorKind::LightRed, 0, 0, 0}; }
    static constexpr Color light_green() { return {ColorKind::LightGreen, 0, 0, 0}; }
    static constexpr Color light_yellow() { return {ColorKind::LightYellow, 0, 0, 0}; }
    static constexpr Color light_blue() { return {ColorKind::LightBlue, 0, 0, 0}; }
    static constexpr Color light_magenta() { return {ColorKind::LightMagenta, 0, 0, 0}; }
    static constexpr Color light_cyan() { return {ColorKind::LightCyan, 0, 0, 0}; }
    static constexpr Color white() { return {ColorKind::White, 0, 0, 0}; }
    static constexpr Color indexed(std::uint8_t idx) { return {ColorKind::Indexed, idx, 0, 0}; }
    static constexpr Color rgb(std::uint8_t r_, std::uint8_t g_, std::uint8_t b_) {
        return {ColorKind::Rgb, r_, g_, b_};
    }

    bool operator==(const Color& o) const = default;
};

namespace modifier {
inline constexpr std::uint16_t NONE = 0;
inline constexpr std::uint16_t BOLD = 1u << 0;
inline constexpr std::uint16_t DIM = 1u << 1;
inline constexpr std::uint16_t ITALIC = 1u << 2;
inline constexpr std::uint16_t UNDERLINED = 1u << 3;
inline constexpr std::uint16_t REVERSED = 1u << 4;
inline constexpr std::uint16_t CROSSED_OUT = 1u << 5;
} // namespace modifier

struct Style {
    std::optional<Color> fg;
    std::optional<Color> bg;
    std::uint16_t mods = modifier::NONE;

    Style with_fg(Color c) const { auto s = *this; s.fg = c; return s; }
    Style with_bg(Color c) const { auto s = *this; s.bg = c; return s; }
    Style with_mod(std::uint16_t m) const { auto s = *this; s.mods |= m; return s; }
    Style bold() const { return with_mod(modifier::BOLD); }
    Style dim() const { return with_mod(modifier::DIM); }
    Style italic() const { return with_mod(modifier::ITALIC); }
    Style underlined() const { return with_mod(modifier::UNDERLINED); }
    Style reversed() const { return with_mod(modifier::REVERSED); }

    Style patch(const Style& other) const {
        Style out = *this;
        if (other.fg) out.fg = other.fg;
        if (other.bg) out.bg = other.bg;
        out.mods |= other.mods;
        return out;
    }

    bool operator==(const Style& o) const = default;
};

struct Span {
    std::string content;
    Style style;

    static Span raw(std::string text) { return {std::move(text), {}}; }
    static Span styled(std::string text, Style s) { return {std::move(text), s}; }
    std::size_t width() const;
    bool operator==(const Span& o) const = default;
};

struct Line {
    std::vector<Span> spans;
    Style style;

    static Line raw(std::string text) { Line l; l.spans.push_back(Span::raw(std::move(text))); return l; }
    static Line styled(std::string text, Style s) { Line l; l.spans.push_back(Span::styled(std::move(text), s)); return l; }
    static Line from_spans(std::vector<Span> sp) { Line l; l.spans = std::move(sp); return l; }

    std::size_t width() const;
    std::string plain_text() const;
    bool operator==(const Line& o) const = default;
};

struct Rect {
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;

    std::uint16_t right() const noexcept { return static_cast<std::uint16_t>(x + width); }
    std::uint16_t bottom() const noexcept { return static_cast<std::uint16_t>(y + height); }
    bool is_empty() const noexcept { return width == 0 || height == 0; }
    Rect inner(std::uint16_t margin_x, std::uint16_t margin_y) const noexcept;

    bool operator==(const Rect& o) const = default;
};

enum class ConstraintKind {
    Length,
    Min,
    Max,
    Percentage,
};

struct Constraint {
    ConstraintKind kind = ConstraintKind::Min;
    std::uint16_t value = 0;

    static constexpr Constraint length(std::uint16_t n) { return {ConstraintKind::Length, n}; }
    static constexpr Constraint min(std::uint16_t n) { return {ConstraintKind::Min, n}; }
    static constexpr Constraint max(std::uint16_t n) { return {ConstraintKind::Max, n}; }
    static constexpr Constraint percentage(std::uint16_t p) { return {ConstraintKind::Percentage, p}; }
};

std::vector<Rect> split_vertical(Rect area, const std::vector<Constraint>& constraints);
std::vector<Rect> split_horizontal(Rect area, const std::vector<Constraint>& constraints);

struct Cell {
    std::string symbol = " ";
    Style style;
    bool skip = false; // Trailing cell of a double-width character
    bool operator==(const Cell& o) const = default;
};

/// Unicode display width of a UTF-8 string (East Asian wide = 2, combining = 0, ASCII = 1).
std::size_t display_width(std::string_view utf8);

class Buffer {
public:
    explicit Buffer(Rect area = {0, 0, 80, 24});

    Rect area() const noexcept { return area_; }
    void resize(Rect area);
    void clear();
    void clear_rect(Rect r, Style fill_style = {});

    Cell& cell_at(std::uint16_t x, std::uint16_t y);
    const Cell& cell_at(std::uint16_t x, std::uint16_t y) const;

    void set_string(std::uint16_t x, std::uint16_t y, std::string_view text, Style style = {});
    std::uint16_t set_stringn(std::uint16_t x, std::uint16_t y, std::string_view text,
                              std::uint16_t max_width, Style style = {});
    void render_line(Rect area, std::uint16_t row, const Line& line);
    void render_box(Rect area, const Line& title, Style border_style,
                    const std::optional<Line>& right_title = std::nullopt);
    void render_wrapped_lines(Rect inner, const std::vector<Line>& lines, std::uint16_t scroll_y);

    /// Extract row `y` as trimmed plain text (for deterministic TestBackend assertions).
    std::string row_text(std::uint16_t y) const;
    std::string dump_plain_text() const;

private:
    Rect area_;
    std::vector<Cell> cells_;
};

enum class KeyCodeKind {
    Char,
    Enter,
    Backspace,
    Delete,
    Left,
    Right,
    Up,
    Down,
    Home,
    End,
    PageUp,
    PageDown,
    Tab,
    BackTab,
    Esc,
    F,
};

namespace key_mod {
inline constexpr std::uint8_t NONE = 0;
inline constexpr std::uint8_t SHIFT = 1u << 0;
inline constexpr std::uint8_t CONTROL = 1u << 1;
inline constexpr std::uint8_t ALT = 1u << 2;
} // namespace key_mod

struct KeyEvent {
    KeyCodeKind kind = KeyCodeKind::Char;
    char32_t ch = 0;
    std::uint8_t f_num = 0;
    std::uint8_t modifiers = key_mod::NONE;

    static KeyEvent character(char32_t c, std::uint8_t mod = key_mod::NONE) {
        return {KeyCodeKind::Char, c, 0, mod};
    }
    static KeyEvent ctrl(char c) {
        return {KeyCodeKind::Char, static_cast<char32_t>(c), 0, key_mod::CONTROL};
    }
    static KeyEvent special(KeyCodeKind k, std::uint8_t mod = key_mod::NONE) {
        return {k, 0, 0, mod};
    }
    static KeyEvent fn_key(std::uint8_t n) { return {KeyCodeKind::F, 0, n, key_mod::NONE}; }

    bool has_ctrl() const noexcept { return (modifiers & key_mod::CONTROL) != 0; }
    bool has_alt() const noexcept { return (modifiers & key_mod::ALT) != 0; }
    bool has_shift() const noexcept { return (modifiers & key_mod::SHIFT) != 0; }
    bool operator==(const KeyEvent& o) const = default;
};

enum class TerminalEventKind {
    Key,
    Paste,
    Resize,
};

struct TerminalEvent {
    TerminalEventKind kind = TerminalEventKind::Key;
    KeyEvent key;
    std::string paste_text;
    std::uint16_t cols = 0;
    std::uint16_t rows = 0;

    static TerminalEvent from_key(KeyEvent k) { return {TerminalEventKind::Key, k, {}, 0, 0}; }
    static TerminalEvent paste(std::string s) { return {TerminalEventKind::Paste, {}, std::move(s), 0, 0}; }
    static TerminalEvent resize(std::uint16_t c, std::uint16_t r) {
        return {TerminalEventKind::Resize, {}, {}, c, r};
    }
};

class TerminalBackend {
public:
    virtual ~TerminalBackend() = default;
    virtual bool enter(std::string* err_out = nullptr) = 0;
    virtual void leave() = 0;
    virtual Rect size() const = 0;
    virtual bool present(const Buffer& buf, std::optional<std::pair<std::uint16_t, std::uint16_t>> cursor) = 0;
    virtual std::optional<TerminalEvent> poll_event(std::chrono::milliseconds timeout) = 0;
};

/// Real POSIX TTY backend using termios, TIOCGWINSZ, alternate screen, bracketed paste,
/// and diffed ANSI SGR output.
class AnsiTerminal final : public TerminalBackend {
public:
    AnsiTerminal();
    ~AnsiTerminal() override;

    bool enter(std::string* err_out = nullptr) override;
    void leave() override;
    Rect size() const override;
    bool present(const Buffer& buf, std::optional<std::pair<std::uint16_t, std::uint16_t>> cursor) override;
    std::optional<TerminalEvent> poll_event(std::chrono::milliseconds timeout) override;

    static void emergency_leave_alt_screen();

private:
    bool active_ = false;
    Buffer prev_buffer_;
    bool has_prev_ = false;
    std::string input_buf_;
    bool in_bracketed_paste_ = false;
    std::string paste_accum_;
};

/// Headless deterministic backend for CI TUI rendering & interaction tests.
class TestBackend final : public TerminalBackend {
public:
    explicit TestBackend(std::uint16_t cols = 120, std::uint16_t rows = 40);

    bool enter(std::string* err_out = nullptr) override;
    void leave() override;
    Rect size() const override { return {0, 0, cols_, rows_}; }
    bool present(const Buffer& buf, std::optional<std::pair<std::uint16_t, std::uint16_t>> cursor) override;
    std::optional<TerminalEvent> poll_event(std::chrono::milliseconds timeout) override;

    void resize(std::uint16_t cols, std::uint16_t rows);
    void push_event(TerminalEvent ev);
    const Buffer& last_buffer() const noexcept { return last_buffer_; }
    std::optional<std::pair<std::uint16_t, std::uint16_t>> last_cursor() const noexcept { return last_cursor_; }
    std::size_t present_count() const noexcept { return present_count_; }

private:
    std::uint16_t cols_ = 120;
    std::uint16_t rows_ = 40;
    Buffer last_buffer_;
    std::optional<std::pair<std::uint16_t, std::uint16_t>> last_cursor_;
    std::vector<TerminalEvent> queued_events_;
    std::size_t present_count_ = 0;
};

} // namespace marmel::ui::tui
