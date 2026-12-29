// SPDX-License-Identifier: AGPL-3.0-only
// Ratatui-equivalent C++20 terminal rendering primitives: Color, Style, Span, Line,
// Rect, Constraint/Layout solver, Cell Buffer, POSIX termios AnsiTerminal, and
// deterministic headless TestBackend for CI TUI verification.
// Rust origin: crossterm + ratatui layer used by src/ui/tui/*.rs.

#include "marmel/ui/tui/backend.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "marmel/text_util.hpp"
#include "marmel/ui/tui/theme.hpp"

namespace marmel::ui::tui {

// ── Width helpers ───────────────────────────────────────────────────────────

std::size_t display_width(std::string_view utf8) {
    return text_util::display_width(utf8);
}

std::size_t Span::width() const {
    return display_width(content);
}

std::size_t Line::width() const {
    std::size_t total = 0;
    for (const auto& s : spans) {
        total += s.width();
    }
    return total;
}

std::string Line::plain_text() const {
    std::string out;
    for (const auto& s : spans) {
        out.append(s.content);
    }
    return out;
}

// ── Rect & Layout solver ────────────────────────────────────────────────────

Rect Rect::inner(std::uint16_t margin_x, std::uint16_t margin_y) const noexcept {
    if (width <= static_cast<std::uint16_t>(2 * margin_x) ||
        height <= static_cast<std::uint16_t>(2 * margin_y)) {
        return Rect{static_cast<std::uint16_t>(x + margin_x),
                    static_cast<std::uint16_t>(y + margin_y), 0, 0};
    }
    return Rect{
        static_cast<std::uint16_t>(x + margin_x),
        static_cast<std::uint16_t>(y + margin_y),
        static_cast<std::uint16_t>(width - 2 * margin_x),
        static_cast<std::uint16_t>(height - 2 * margin_y),
    };
}

namespace {

std::vector<std::uint16_t> solve_constraints(std::uint16_t total,
                                             const std::vector<Constraint>& constraints) {
    const std::size_t n = constraints.size();
    std::vector<std::uint16_t> sizes(n, 0);
    if (n == 0 || total == 0) {
        return sizes;
    }

    // Compute effective desired size and bounds for each constraint.
    std::vector<std::size_t> min_s(n, 0);
    std::vector<std::size_t> pref_s(n, 0);
    std::vector<std::size_t> max_s(n, std::numeric_limits<std::size_t>::max());
    std::vector<bool> is_fixed(n, false);
    std::vector<bool> is_growable(n, false);

    const std::size_t tot = total;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = constraints[i];
        switch (c.kind) {
            case ConstraintKind::Length:
                min_s[i] = c.value;
                pref_s[i] = c.value;
                max_s[i] = c.value;
                is_fixed[i] = true;
                break;
            case ConstraintKind::Min:
                min_s[i] = c.value;
                pref_s[i] = c.value;
                max_s[i] = std::numeric_limits<std::size_t>::max();
                is_growable[i] = true;
                break;
            case ConstraintKind::Max:
                min_s[i] = 0;
                pref_s[i] = c.value;
                max_s[i] = c.value;
                break;
            case ConstraintKind::Percentage: {
                const std::size_t pct = (tot * c.value) / 100;
                min_s[i] = pct;
                pref_s[i] = pct;
                max_s[i] = pct;
                is_fixed[i] = true;
                break;
            }
        }
    }

    // Step 1: assign fixed / minimum sizes.
    std::size_t used = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t want = std::min(min_s[i], tot);
        sizes[i] = static_cast<std::uint16_t>(std::min(want, tot - std::min(used, tot)));
        used += sizes[i];
    }

    if (used < tot) {
        // Step 2: distribute remaining to growable (Min) elements.
        std::vector<std::size_t> grow_idx;
        for (std::size_t i = 0; i < n; ++i) {
            if (is_growable[i] || (!is_fixed[i] && max_s[i] > sizes[i])) {
                grow_idx.push_back(i);
            }
        }
        // First pass: give any unallocated Min preference or Max preference up to max.
        if (!grow_idx.empty()) {
            std::size_t rem = tot - used;
            // Distribute evenly across Min/growable first.
            bool progressed = true;
            while (rem > 0 && progressed) {
                progressed = false;
                // Prefer growable (Min) elements if any are under max; else all non-fixed.
                std::vector<std::size_t> active;
                for (std::size_t idx : grow_idx) {
                    if (sizes[idx] < max_s[idx]) {
                        active.push_back(idx);
                    }
                }
                if (active.empty()) {
                    break;
                }
                std::size_t share = rem / active.size();
                std::size_t extra = rem % active.size();
                if (share == 0 && extra > 0) {
                    share = 1;
                    extra = 0;
                }
                for (std::size_t k = 0; k < active.size() && rem > 0; ++k) {
                    const std::size_t idx = active[k];
                    std::size_t give = share + (k < extra ? 1 : 0);
                    const std::size_t cap = max_s[idx] - sizes[idx];
                    if (give > cap) give = cap;
                    if (give > rem) give = rem;
                    if (give > 0) {
                        sizes[idx] = static_cast<std::uint16_t>(sizes[idx] + give);
                        rem -= give;
                        used += give;
                        progressed = true;
                    }
                }
            }
            // If still remaining space (e.g. all constraints fixed but total larger), expand last Percentage/Length proportionally or leave at Start.
            if (used < tot) {
                // Expand growable or last element (Legacy/Start flex fills contiguous area).
                std::size_t tail_rem = tot - used;
                for (std::size_t i = 0; i < n && tail_rem > 0; ++i) {
                    if (!is_fixed[i] && sizes[i] < max_s[i]) {
                        const std::size_t cap = std::min(max_s[i] - sizes[i], tail_rem);
                        sizes[i] = static_cast<std::uint16_t>(sizes[i] + cap);
                        tail_rem -= cap;
                        used += cap;
                    }
                }
                if (tail_rem > 0 && !is_fixed.empty()) {
                    // Add remainder to the last flexible / percentage element.
                    for (std::size_t i = n; i > 0 && tail_rem > 0; --i) {
                        const std::size_t idx = i - 1;
                        if (constraints[idx].kind == ConstraintKind::Percentage ||
                            constraints[idx].kind == ConstraintKind::Min) {
                            sizes[idx] = static_cast<std::uint16_t>(sizes[idx] + tail_rem);
                            used += tail_rem;
                            tail_rem = 0;
                        }
                    }
                }
            }
        }
    } else if (used > tot) {
        // Total minimums exceed available space: shrink proportionally from the end.
        std::size_t excess = used - tot;
        for (std::size_t i = n; i > 0 && excess > 0; --i) {
            const std::size_t idx = i - 1;
            const std::size_t cut = std::min<std::size_t>(sizes[idx], excess);
            sizes[idx] = static_cast<std::uint16_t>(sizes[idx] - cut);
            excess -= cut;
        }
    }

    return sizes;
}

std::vector<Rect> split_axis(Rect area, const std::vector<Constraint>& constraints, bool vertical) {
    const std::uint16_t total = vertical ? area.height : area.width;
    const auto sizes = solve_constraints(total, constraints);
    std::vector<Rect> out;
    out.reserve(sizes.size());
    std::uint16_t pos = vertical ? area.y : area.x;
    for (std::uint16_t sz : sizes) {
        if (vertical) {
            out.push_back(Rect{area.x, pos, area.width, sz});
        } else {
            out.push_back(Rect{pos, area.y, sz, area.height});
        }
        pos = static_cast<std::uint16_t>(pos + sz);
    }
    return out;
}

} // namespace

std::vector<Rect> split_vertical(Rect area, const std::vector<Constraint>& constraints) {
    return split_axis(area, constraints, true);
}

std::vector<Rect> split_horizontal(Rect area, const std::vector<Constraint>& constraints) {
    return split_axis(area, constraints, false);
}

// ── Buffer ──────────────────────────────────────────────────────────────────

Buffer::Buffer(Rect area) : area_(area) {
    resize(area);
}

void Buffer::resize(Rect area) {
    area_ = area;
    cells_.assign(static_cast<std::size_t>(area_.width) * static_cast<std::size_t>(area_.height), Cell{});
}

void Buffer::clear() {
    for (auto& c : cells_) {
        c = Cell{};
    }
}

void Buffer::clear_rect(Rect r, Style fill_style) {
    if (area_.width == 0 || area_.height == 0 || r.is_empty()) {
        return;
    }
    const std::uint16_t x0 = std::max(r.x, area_.x);
    const std::uint16_t y0 = std::max(r.y, area_.y);
    const std::uint16_t x1 = std::min<std::uint16_t>(r.right(), area_.right());
    const std::uint16_t y1 = std::min<std::uint16_t>(r.bottom(), area_.bottom());
    for (std::uint16_t y = y0; y < y1; ++y) {
        for (std::uint16_t x = x0; x < x1; ++x) {
            Cell& c = cells_[static_cast<std::size_t>(y - area_.y) * area_.width + (x - area_.x)];
            c.symbol = " ";
            c.style = fill_style;
            c.skip = false;
        }
    }
}

Cell& Buffer::cell_at(std::uint16_t x, std::uint16_t y) {
    static Cell dummy;
    if (x < area_.x || y < area_.y || x >= area_.right() || y >= area_.bottom()) {
        return dummy;
    }
    return cells_[static_cast<std::size_t>(y - area_.y) * area_.width + (x - area_.x)];
}

const Cell& Buffer::cell_at(std::uint16_t x, std::uint16_t y) const {
    static const Cell dummy;
    if (x < area_.x || y < area_.y || x >= area_.right() || y >= area_.bottom()) {
        return dummy;
    }
    return cells_[static_cast<std::size_t>(y - area_.y) * area_.width + (x - area_.x)];
}

namespace {

std::string encode_utf8(char32_t cp) {
    std::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

} // namespace

std::uint16_t Buffer::set_stringn(std::uint16_t x, std::uint16_t y, std::string_view text,
                                  std::uint16_t max_width, Style style) {
    if (area_.width == 0 || area_.height == 0 || max_width == 0) {
        return 0;
    }
    if (x < area_.x || y < area_.y || x >= area_.right() || y >= area_.bottom()) {
        return 0;
    }
    const std::uint16_t limit = std::min<std::uint16_t>(max_width, static_cast<std::uint16_t>(area_.right() - x));
    std::uint16_t col = 0;
    std::size_t pos = 0;
    std::optional<std::uint16_t> last_col;

    while (pos < text.size() && col < limit) {
        const char32_t cp = text_util::next_utf8_codepoint(text, pos);
        if (cp == '\n' || cp == '\r' || cp == '\t') {
            break;
        }
        const int w = text_util::codepoint_display_width(cp);
        if (w == 0) {
            if (last_col.has_value()) {
                Cell& prev = cell_at(static_cast<std::uint16_t>(x + *last_col), y);
                prev.symbol.append(encode_utf8(cp));
            }
            continue;
        }
        const std::uint16_t cw = static_cast<std::uint16_t>(std::min(w, 2));
        if (col + cw > limit) {
            break;
        }
        const std::uint16_t cx = static_cast<std::uint16_t>(x + col);
        // If overwriting the trailing half of a previous wide char, clear its lead cell.
        if (cell_at(cx, y).skip && cx > area_.x) {
            Cell& prev_lead = cell_at(static_cast<std::uint16_t>(cx - 1), y);
            prev_lead.symbol = " ";
            prev_lead.skip = false;
        }
        // If overwriting the lead half of a previous wide char, clear its trail cell.
        if (cx + 1 < area_.right() && cell_at(static_cast<std::uint16_t>(cx + 1), y).skip) {
            Cell& prev_trail = cell_at(static_cast<std::uint16_t>(cx + 1), y);
            prev_trail.symbol = " ";
            prev_trail.skip = false;
        }
        if (cw == 2 && cx + 2 < area_.right() && cell_at(static_cast<std::uint16_t>(cx + 2), y).skip) {
            Cell& next_trail = cell_at(static_cast<std::uint16_t>(cx + 2), y);
            next_trail.symbol = " ";
            next_trail.skip = false;
        }
        Cell& lead = cell_at(cx, y);
        lead.symbol = encode_utf8(cp);
        lead.style = style;
        lead.skip = false;
        if (cw == 2 && cx + 1 < area_.right()) {
            Cell& trail = cell_at(static_cast<std::uint16_t>(cx + 1), y);
            trail.symbol.clear();
            trail.style = style;
            trail.skip = true;
        }
        last_col = col;
        col = static_cast<std::uint16_t>(col + cw);
    }
    return col;
}

void Buffer::set_string(std::uint16_t x, std::uint16_t y, std::string_view text, Style style) {
    const std::uint16_t max_w = (x < area_.right()) ? static_cast<std::uint16_t>(area_.right() - x) : 0;
    set_stringn(x, y, text, max_w, style);
}

void Buffer::render_line(Rect area, std::uint16_t row, const Line& line) {
    if (area.is_empty() || row >= area.height) {
        return;
    }
    const std::uint16_t y = static_cast<std::uint16_t>(area.y + row);
    std::uint16_t col = 0;
    for (const auto& span : line.spans) {
        if (col >= area.width) {
            break;
        }
        const std::uint16_t remaining = static_cast<std::uint16_t>(area.width - col);
        const std::uint16_t written =
            set_stringn(static_cast<std::uint16_t>(area.x + col), y, span.content, remaining, span.style);
        col = static_cast<std::uint16_t>(col + written);
    }
}

void Buffer::render_box(Rect area, const Line& title, Style border_style,
                        const std::optional<Line>& right_title) {
    if (area.width < 2 || area.height < 2) {
        return;
    }
    const std::uint16_t x0 = area.x;
    const std::uint16_t y0 = area.y;
    const std::uint16_t x1 = static_cast<std::uint16_t>(area.right() - 1);
    const std::uint16_t y1 = static_cast<std::uint16_t>(area.bottom() - 1);

    // Top border
    set_string(x0, y0, "┌", border_style);
    for (std::uint16_t x = static_cast<std::uint16_t>(x0 + 1); x < x1; ++x) {
        set_string(x, y0, "─", border_style);
    }
    set_string(x1, y0, "┐", border_style);

    // Bottom border
    set_string(x0, y1, "└", border_style);
    for (std::uint16_t x = static_cast<std::uint16_t>(x0 + 1); x < x1; ++x) {
        set_string(x, y1, "─", border_style);
    }
    set_string(x1, y1, "┘", border_style);

    // Side borders
    for (std::uint16_t y = static_cast<std::uint16_t>(y0 + 1); y < y1; ++y) {
        set_string(x0, y, "│", border_style);
        set_string(x1, y, "│", border_style);
    }

    // Left title on top border
    if (!title.spans.empty() && area.width > 2) {
        const std::uint16_t max_w = static_cast<std::uint16_t>(area.width - 2);
        std::uint16_t col = 0;
        for (const auto& sp : title.spans) {
            if (col >= max_w) break;
            const Style st = (sp.style == Style{}) ? border_style : sp.style;
            const std::uint16_t rem = static_cast<std::uint16_t>(max_w - col);
            const std::uint16_t w = set_stringn(static_cast<std::uint16_t>(x0 + 1 + col), y0, sp.content, rem, st);
            col = static_cast<std::uint16_t>(col + w);
        }
    }

    // Right title on top border
    if (right_title.has_value() && area.width > 4) {
        const std::uint16_t rw = static_cast<std::uint16_t>(
            std::min<std::size_t>(right_title->width(), static_cast<std::size_t>(area.width - 2)));
        if (rw > 0) {
            const std::uint16_t start_x = static_cast<std::uint16_t>(x1 - rw);
            std::uint16_t col = 0;
            for (const auto& sp : right_title->spans) {
                if (col >= rw) break;
                const Style st = (sp.style == Style{}) ? border_style : sp.style;
                const std::uint16_t rem = static_cast<std::uint16_t>(rw - col);
                const std::uint16_t w = set_stringn(static_cast<std::uint16_t>(start_x + col), y0, sp.content, rem, st);
                col = static_cast<std::uint16_t>(col + w);
            }
        }
    }
}

namespace {

// Wrap a single Line into visual lines of at most `width` display columns.
std::vector<Line> wrap_single_line(const Line& line, std::size_t width) {
    std::vector<Line> out;
    if (width == 0) {
        out.push_back(line);
        return out;
    }

    // Flatten spans into styled bytes/codepoints preserving span boundaries.
    struct StyledCp {
        char32_t cp;
        std::string bytes;
        Style style;
        bool is_ws;
        std::size_t w;
    };
    std::vector<StyledCp> cps;
    for (const auto& sp : line.spans) {
        const Style st = (sp.style == Style{}) ? line.style : sp.style.patch(line.style);
        std::size_t p = 0;
        while (p < sp.content.size()) {
            const char32_t cp = text_util::next_utf8_codepoint(sp.content, p);
            if (cp == '\t') {
                for (int k = 0; k < 4; ++k) {
                    cps.push_back({' ', " ", st, true, 1});
                }
                continue;
            }
            if (cp == '\n' || cp == '\r') {
                continue;
            }
            const int w = text_util::codepoint_display_width(cp);
            const bool is_ws = (cp == ' ');
            cps.push_back({cp, encode_utf8(cp), st, is_ws, w > 0 ? static_cast<std::size_t>(w) : 0});
        }
    }

    if (cps.empty()) {
        out.emplace_back();
        return out;
    }

    auto push_to_current = [](Line& cur, std::string_view text, Style st) {
        if (text.empty()) return;
        if (!cur.spans.empty() && cur.spans.back().style == st) {
            cur.spans.back().content.append(text);
        } else {
            cur.spans.push_back(Span::styled(std::string(text), st));
        }
    };

    Line cur;
    std::size_t cur_w = 0;

    struct Token {
        std::vector<StyledCp> chars;
        std::size_t width = 0;
        bool is_ws = false;
    };
    std::vector<Token> tokens;
    for (const auto& c : cps) {
        if (tokens.empty() || tokens.back().is_ws != c.is_ws) {
            Token t;
            t.is_ws = c.is_ws;
            t.chars.push_back(c);
            t.width = c.w;
            tokens.push_back(std::move(t));
        } else {
            tokens.back().chars.push_back(c);
            tokens.back().width += c.w;
        }
    }

    for (const auto& tok : tokens) {
        if (tok.is_ws) {
            if (cur_w + tok.width <= width || cur_w == 0) {
                for (const auto& c : tok.chars) {
                    push_to_current(cur, c.bytes, c.style);
                    cur_w += c.w;
                }
            } else {
                out.push_back(std::move(cur));
                cur = Line{};
                cur_w = 0;
                // Keeping leading spaces on wrapped line? Trim in Wrap{trim:false}? Ratatui keeps them.
                std::size_t over = 0;
                for (const auto& c : tok.chars) {
                    if (over + c.w > width && over > 0) {
                        out.push_back(std::move(cur));
                        cur = Line{};
                        over = 0;
                    }
                    push_to_current(cur, c.bytes, c.style);
                    over += c.w;
                }
                cur_w = over;
            }
        } else {
            if (cur_w > 0 && cur_w + tok.width > width) {
                out.push_back(std::move(cur));
                cur = Line{};
                cur_w = 0;
            }
            if (tok.width <= width) {
                for (const auto& c : tok.chars) {
                    push_to_current(cur, c.bytes, c.style);
                    cur_w += c.w;
                }
            } else {
                // Long word exceeds width: hard-wrap by display width.
                for (const auto& c : tok.chars) {
                    if (cur_w > 0 && cur_w + c.w > width) {
                        out.push_back(std::move(cur));
                        cur = Line{};
                        cur_w = 0;
                    }
                    push_to_current(cur, c.bytes, c.style);
                    cur_w += c.w;
                }
            }
        }
    }
    if (!cur.spans.empty() || out.empty()) {
        out.push_back(std::move(cur));
    }
    return out;
}

} // namespace

void Buffer::render_wrapped_lines(Rect inner, const std::vector<Line>& lines, std::uint16_t scroll_y) {
    if (inner.is_empty()) {
        return;
    }
    std::vector<Line> wrapped;
    for (const auto& l : lines) {
        auto sub = wrap_single_line(l, inner.width);
        wrapped.insert(wrapped.end(), sub.begin(), sub.end());
    }
    std::uint16_t row = 0;
    for (std::size_t i = scroll_y; i < wrapped.size() && row < inner.height; ++i, ++row) {
        render_line(inner, row, wrapped[i]);
    }
}

std::string Buffer::row_text(std::uint16_t y) const {
    if (y < area_.y || y >= area_.bottom()) {
        return {};
    }
    std::string out;
    for (std::uint16_t x = area_.x; x < area_.right(); ++x) {
        const Cell& c = cell_at(x, y);
        if (c.skip) continue;
        if (!c.symbol.empty()) {
            out.append(c.symbol);
        }
    }
    return std::string(text_util::trim_end(out));
}

std::string Buffer::dump_plain_text() const {
    std::string out;
    for (std::uint16_t y = area_.y; y < area_.bottom(); ++y) {
        if (y > area_.y) out.push_back('\n');
        out.append(row_text(y));
    }
    return out;
}

// ── POSIX AnsiTerminal ──────────────────────────────────────────────────────

namespace {

struct SavedTermios {
    std::atomic<bool> saved{false};
    termios orig{};
    std::atomic<bool> active{false};
};

SavedTermios& global_tty() {
    static SavedTermios tty;
    return tty;
}

void write_all_fd(int fd, std::string_view data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += static_cast<std::size_t>(n);
    }
}

std::string sgr_for_style(const Style& st) {
    std::string seq = "\x1b[0";
    if ((st.mods & modifier::BOLD) != 0) seq.append(";1");
    if ((st.mods & modifier::DIM) != 0) seq.append(";2");
    if ((st.mods & modifier::ITALIC) != 0) seq.append(";3");
    if ((st.mods & modifier::UNDERLINED) != 0) seq.append(";4");
    if ((st.mods & modifier::REVERSED) != 0) seq.append(";7");
    if ((st.mods & modifier::CROSSED_OUT) != 0) seq.append(";9");

    auto color_code_fg = [&](const Color& c) {
        switch (c.kind) {
            case ColorKind::Reset: break;
            case ColorKind::Black: seq.append(";30"); break;
            case ColorKind::Red: seq.append(";31"); break;
            case ColorKind::Green: seq.append(";32"); break;
            case ColorKind::Yellow: seq.append(";33"); break;
            case ColorKind::Blue: seq.append(";34"); break;
            case ColorKind::Magenta: seq.append(";35"); break;
            case ColorKind::Cyan: seq.append(";36"); break;
            case ColorKind::Gray: seq.append(";37"); break;
            case ColorKind::DarkGray: seq.append(";90"); break;
            case ColorKind::LightRed: seq.append(";91"); break;
            case ColorKind::LightGreen: seq.append(";92"); break;
            case ColorKind::LightYellow: seq.append(";93"); break;
            case ColorKind::LightBlue: seq.append(";94"); break;
            case ColorKind::LightMagenta: seq.append(";95"); break;
            case ColorKind::LightCyan: seq.append(";96"); break;
            case ColorKind::White: seq.append(";97"); break;
            case ColorKind::Indexed:
                seq.append(";38;5;").append(std::to_string(c.r));
                break;
            case ColorKind::Rgb:
                seq.append(";38;2;").append(std::to_string(c.r))
                    .append(";").append(std::to_string(c.g))
                    .append(";").append(std::to_string(c.b));
                break;
        }
    };
    auto color_code_bg = [&](const Color& c) {
        switch (c.kind) {
            case ColorKind::Reset: break;
            case ColorKind::Black: seq.append(";40"); break;
            case ColorKind::Red: seq.append(";41"); break;
            case ColorKind::Green: seq.append(";42"); break;
            case ColorKind::Yellow: seq.append(";43"); break;
            case ColorKind::Blue: seq.append(";44"); break;
            case ColorKind::Magenta: seq.append(";45"); break;
            case ColorKind::Cyan: seq.append(";46"); break;
            case ColorKind::Gray: seq.append(";47"); break;
            case ColorKind::DarkGray: seq.append(";100"); break;
            case ColorKind::LightRed: seq.append(";101"); break;
            case ColorKind::LightGreen: seq.append(";102"); break;
            case ColorKind::LightYellow: seq.append(";103"); break;
            case ColorKind::LightBlue: seq.append(";104"); break;
            case ColorKind::LightMagenta: seq.append(";105"); break;
            case ColorKind::LightCyan: seq.append(";106"); break;
            case ColorKind::White: seq.append(";107"); break;
            case ColorKind::Indexed:
                seq.append(";48;5;").append(std::to_string(c.r));
                break;
            case ColorKind::Rgb:
                seq.append(";48;2;").append(std::to_string(c.r))
                    .append(";").append(std::to_string(c.g))
                    .append(";").append(std::to_string(c.b));
                break;
        }
    };

    if (st.fg.has_value()) color_code_fg(*st.fg);
    if (st.bg.has_value()) color_code_bg(*st.bg);
    seq.push_back('m');
    return seq;
}

std::uint8_t parse_csi_modifier(int param) noexcept {
    // xterm modifier: 1=none, 2=Shift, 3=Alt, 4=Shift+Alt, 5=Ctrl,
    // 6=Shift+Ctrl, 7=Alt+Ctrl, 8=Shift+Alt+Ctrl
    if (param <= 1) return key_mod::NONE;
    const int bits = param - 1;
    std::uint8_t mod = key_mod::NONE;
    if ((bits & 1) != 0) mod |= key_mod::SHIFT;
    if ((bits & 2) != 0) mod |= key_mod::ALT;
    if ((bits & 4) != 0) mod |= key_mod::CONTROL;
    return mod;
}

std::optional<TerminalEvent> parse_buffered_event(std::string& input_buf,
                                                  bool& in_bracketed_paste,
                                                  std::string& paste_accum) {
    while (true) {
        if (input_buf.empty()) return std::nullopt;

        if (in_bracketed_paste) {
            const std::size_t end_marker = input_buf.find("\x1b[201~");
            if (end_marker != std::string::npos) {
                paste_accum.append(input_buf.substr(0, end_marker));
                input_buf.erase(0, end_marker + 6);
                in_bracketed_paste = false;
                std::string text = std::move(paste_accum);
                paste_accum.clear();
                return TerminalEvent::paste(std::move(text));
            }
            if (input_buf.size() > 5) {
                const std::size_t keep = input_buf.size() - 5;
                paste_accum.append(input_buf.substr(0, keep));
                input_buf.erase(0, keep);
            }
            return std::nullopt;
        }

        if (input_buf.starts_with("\x1b[200~")) {
            input_buf.erase(0, 6);
            in_bracketed_paste = true;
            paste_accum.clear();
            continue;
        }

        const unsigned char b0 = static_cast<unsigned char>(input_buf[0]);

        if (b0 == 0x1B) {
            if (input_buf.size() == 1) {
                struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
                const int r = ::poll(&pfd, 1, 25);
                if (r > 0) {
                    char tmp[64];
                    const ssize_t n = ::read(STDIN_FILENO, tmp, sizeof(tmp));
                    if (n > 0) input_buf.append(tmp, static_cast<std::size_t>(n));
                }
                if (input_buf.size() == 1) {
                    input_buf.erase(0, 1);
                    return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Esc));
                }
            }
            if (input_buf.size() >= 2) {
                const char b1 = input_buf[1];
                if (b1 == '[') {
                    std::size_t end = 2;
                    while (end < input_buf.size()) {
                        const unsigned char c = static_cast<unsigned char>(input_buf[end]);
                        if (c >= 0x40 && c <= 0x7E) break;
                        ++end;
                    }
                    if (end >= input_buf.size()) {
                        return std::nullopt;
                    }
                    const char final_b = input_buf[end];
                    const std::string params = input_buf.substr(2, end - 2);
                    input_buf.erase(0, end + 1);

                    std::vector<int> nums;
                    if (!params.empty()) {
                        std::size_t s = 0;
                        while (s <= params.size()) {
                            const std::size_t semi = params.find(';', s);
                            const std::string tok = (semi == std::string::npos)
                                ? params.substr(s)
                                : params.substr(s, semi - s);
                            nums.push_back(tok.empty() ? 0 : std::atoi(tok.c_str()));
                            if (semi == std::string::npos) break;
                            s = semi + 1;
                        }
                    }
                    const int p1 = nums.empty() ? 0 : nums[0];
                    const std::uint8_t mod = nums.size() >= 2 ? parse_csi_modifier(nums[1]) : key_mod::NONE;

                    switch (final_b) {
                        case 'A':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Up, mod));
                        case 'B':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Down, mod));
                        case 'C':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Right, mod));
                        case 'D':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Left, mod));
                        case 'H':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Home, mod));
                        case 'F':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::End, mod));
                        case 'Z':
                            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::BackTab, key_mod::SHIFT));
                        case 'u': {
                            if (p1 > 0) {
                                if (p1 == 13) {
                                    return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Enter, mod));
                                }
                                if (p1 == 9) {
                                    return TerminalEvent::from_key(KeyEvent::special(
                                        (mod & key_mod::SHIFT) ? KeyCodeKind::BackTab : KeyCodeKind::Tab, mod));
                                }
                                if (p1 == 27) {
                                    return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Esc, mod));
                                }
                                if (p1 == 127) {
                                    return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Backspace, mod));
                                }
                                KeyEvent k = KeyEvent::character(static_cast<char32_t>(p1), mod);
                                if ((mod & key_mod::CONTROL) != 0 && p1 < 128) {
                                    char lc = static_cast<char>(p1);
                                    if (lc >= 'A' && lc <= 'Z') lc = static_cast<char>(lc - 'A' + 'a');
                                    k = KeyEvent::ctrl(lc);
                                }
                                return TerminalEvent::from_key(k);
                            }
                            return std::nullopt;
                        }
                        case '~': {
                            if (p1 == 1 || p1 == 7) {
                                return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Home, mod));
                            }
                            if (p1 == 4 || p1 == 8) {
                                return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::End, mod));
                            }
                            if (p1 == 2) {
                                return std::nullopt;
                            }
                            if (p1 == 3) {
                                return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Delete, mod));
                            }
                            if (p1 == 5) {
                                return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::PageUp, mod));
                            }
                            if (p1 == 6) {
                                return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::PageDown, mod));
                            }
                            if (p1 == 11) return TerminalEvent::from_key(KeyEvent::fn_key(1));
                            if (p1 == 12) return TerminalEvent::from_key(KeyEvent::fn_key(2));
                            if (p1 == 13) return TerminalEvent::from_key(KeyEvent::fn_key(3));
                            if (p1 == 14) return TerminalEvent::from_key(KeyEvent::fn_key(4));
                            if (p1 == 15) return TerminalEvent::from_key(KeyEvent::fn_key(5));
                            if (p1 == 17) return TerminalEvent::from_key(KeyEvent::fn_key(6));
                            if (p1 == 18) return TerminalEvent::from_key(KeyEvent::fn_key(7));
                            if (p1 == 19) return TerminalEvent::from_key(KeyEvent::fn_key(8));
                            if (p1 == 20) return TerminalEvent::from_key(KeyEvent::fn_key(9));
                            if (p1 == 21) return TerminalEvent::from_key(KeyEvent::fn_key(10));
                            if (p1 == 23) return TerminalEvent::from_key(KeyEvent::fn_key(11));
                            if (p1 == 24) return TerminalEvent::from_key(KeyEvent::fn_key(12));
                            return std::nullopt;
                        }
                        default:
                            return std::nullopt;
                    }
                }
                if (b1 == 'O' && input_buf.size() >= 3) {
                    const char b2 = input_buf[2];
                    input_buf.erase(0, 3);
                    switch (b2) {
                        case 'P': return TerminalEvent::from_key(KeyEvent::fn_key(1));
                        case 'Q': return TerminalEvent::from_key(KeyEvent::fn_key(2));
                        case 'R': return TerminalEvent::from_key(KeyEvent::fn_key(3));
                        case 'S': return TerminalEvent::from_key(KeyEvent::fn_key(4));
                        case 'H': return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Home));
                        case 'F': return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::End));
                        default: return std::nullopt;
                    }
                }
                std::size_t pos = 1;
                const char32_t cp = text_util::next_utf8_codepoint(input_buf, pos);
                input_buf.erase(0, pos);
                return TerminalEvent::from_key(KeyEvent::character(cp, key_mod::ALT));
            }
        }

        if (b0 == '\r' || b0 == '\n') {
            input_buf.erase(0, 1);
            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Enter));
        }
        if (b0 == 0x7F || b0 == 0x08) {
            input_buf.erase(0, 1);
            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Backspace));
        }
        if (b0 == '\t') {
            input_buf.erase(0, 1);
            return TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Tab));
        }
        if (b0 >= 1 && b0 <= 26) {
            input_buf.erase(0, 1);
            const char letter = static_cast<char>('a' + (b0 - 1));
            return TerminalEvent::from_key(KeyEvent::ctrl(letter));
        }
        if (b0 == 0) {
            input_buf.erase(0, 1);
            return TerminalEvent::from_key(KeyEvent::ctrl(' '));
        }

        std::size_t expected = 1;
        if ((b0 & 0xE0) == 0xC0) expected = 2;
        else if ((b0 & 0xF0) == 0xE0) expected = 3;
        else if ((b0 & 0xF8) == 0xF0) expected = 4;
        if (input_buf.size() < expected) {
            return std::nullopt;
        }
        std::size_t pos = 0;
        const char32_t cp = text_util::next_utf8_codepoint(input_buf, pos);
        input_buf.erase(0, pos);
        return TerminalEvent::from_key(KeyEvent::character(cp));
    }
}

} // namespace

AnsiTerminal::AnsiTerminal() = default;

AnsiTerminal::~AnsiTerminal() {
    leave();
}

bool AnsiTerminal::enter(std::string* err_out) {
    if (active_) return true;

    auto& tty = global_tty();
    if (!tty.saved.load(std::memory_order_relaxed)) {
        if (::tcgetattr(STDIN_FILENO, &tty.orig) == 0) {
            tty.saved.store(true, std::memory_order_release);
            termios raw = tty.orig;
            raw.c_iflag &= static_cast<tcflag_t>(~(BRKINT | ICRNL | INPCK | ISTRIP | IXON));
            raw.c_oflag &= static_cast<tcflag_t>(~(OPOST));
            raw.c_cflag |= CS8;
            raw.c_lflag &= static_cast<tcflag_t>(~(ECHO | ICANON | IEXTEN | ISIG));
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
                if (err_out) *err_out = std::string("tcsetattr failed: ") + std::strerror(errno);
                tty.saved.store(false, std::memory_order_release);
                return false;
            }
        }
    }

    // Enter alternate screen, bracketed paste, kitty disambiguate, hide cursor.
    write_all_fd(STDOUT_FILENO,
                 "\x1b[?1049h"
                 "\x1b[?1h\x1b="
                 "\x1b[?2004h"
                 "\x1b[>1u"
                 "\x1b[?25l");
    active_ = true;
    tty.active.store(true, std::memory_order_release);
    has_prev_ = false;
    input_buf_.clear();
    in_bracketed_paste_ = false;
    paste_accum_.clear();
    return true;
}

void AnsiTerminal::leave() {
    if (!active_) return;
    active_ = false;
    emergency_leave_alt_screen();
    prev_buffer_ = Buffer{};
    has_prev_ = false;
    input_buf_.clear();
    in_bracketed_paste_ = false;
    paste_accum_.clear();
}

void AnsiTerminal::emergency_leave_alt_screen() {
    auto& tty = global_tty();
    if (!tty.active.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    static constexpr std::string_view RESET_BURST =
        "\x1b[<u"
        "\x1b[?1049l"
        "\x1b[?1000l\x1b[?1006l"
        "\x1b[?2004l"
        "\x1b[?25h";
    write_all_fd(STDOUT_FILENO, RESET_BURST);
    if (tty.saved.load(std::memory_order_acquire)) {
        ::tcsetattr(STDIN_FILENO, TCSANOW, &tty.orig);
    }
}

Rect AnsiTerminal::size() const {
    struct winsize ws{};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        return Rect{0, 0, ws.ws_col, ws.ws_row};
    }
    std::uint16_t cols = 80;
    std::uint16_t rows = 24;
    if (const char* c = std::getenv("COLUMNS"); c != nullptr) {
        const int v = std::atoi(c);
        if (v > 0 && v <= 65535) cols = static_cast<std::uint16_t>(v);
    }
    if (const char* r = std::getenv("LINES"); r != nullptr) {
        const int v = std::atoi(r);
        if (v > 0 && v <= 65535) rows = static_cast<std::uint16_t>(v);
    }
    return Rect{0, 0, cols, rows};
}

bool AnsiTerminal::present(const Buffer& buf, std::optional<std::pair<std::uint16_t, std::uint16_t>> cursor) {
    if (!active_) return false;
    const Rect area = buf.area();
    const bool can_diff = has_prev_ && prev_buffer_.area() == area;

    std::string out;
    out.reserve(4096);
    Style cur_style;
    bool style_init = false;

    for (std::uint16_t y = 0; y < area.height; ++y) {
        std::uint16_t x = 0;
        while (x < area.width) {
            const Cell& cell = buf.cell_at(static_cast<std::uint16_t>(area.x + x),
                                           static_cast<std::uint16_t>(area.y + y));
            if (cell.skip) {
                ++x;
                continue;
            }
            if (can_diff) {
                const Cell& prev = prev_buffer_.cell_at(static_cast<std::uint16_t>(area.x + x),
                                                        static_cast<std::uint16_t>(area.y + y));
                if (cell == prev) {
                    ++x;
                    continue;
                }
            }
            // Position cursor at (x, y) and emit SGR + symbol.
            out.append("\x1b[");
            out.append(std::to_string(static_cast<unsigned>(y) + 1));
            out.push_back(';');
            out.append(std::to_string(static_cast<unsigned>(x) + 1));
            out.push_back('H');

            if (!style_init || !(cell.style == cur_style)) {
                out.append(sgr_for_style(cell.style));
                cur_style = cell.style;
                style_init = true;
            }
            if (!cell.symbol.empty()) {
                out.append(cell.symbol);
            }
            const std::size_t w = std::max<std::size_t>(display_width(cell.symbol), 1);
            x = static_cast<std::uint16_t>(x + w);
        }
    }

    if (style_init) {
        out.append("\x1b[0m");
    }
    if (cursor.has_value()) {
        out.append("\x1b[");
        out.append(std::to_string(static_cast<unsigned>(cursor->second) + 1));
        out.push_back(';');
        out.append(std::to_string(static_cast<unsigned>(cursor->first) + 1));
        out.append("H\x1b[?25h");
    } else {
        out.append("\x1b[?25l");
    }

    write_all_fd(STDOUT_FILENO, out);
    prev_buffer_ = buf;
    has_prev_ = true;
    return true;
}

std::optional<TerminalEvent> AnsiTerminal::poll_event(std::chrono::milliseconds timeout) {
    if (!active_) return std::nullopt;

    if (auto ev = parse_buffered_event(input_buf_, in_bracketed_paste_, paste_accum_)) {
        return ev;
    }

    struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
    const int ms = static_cast<int>(std::clamp<std::int64_t>(timeout.count(), 0, 1000));
    const int pr = ::poll(&pfd, 1, ms);
    if (pr > 0 && (pfd.revents & POLLIN) != 0) {
        char tmp[256];
        const ssize_t n = ::read(STDIN_FILENO, tmp, sizeof(tmp));
        if (n > 0) {
            input_buf_.append(tmp, static_cast<std::size_t>(n));
            return parse_buffered_event(input_buf_, in_bracketed_paste_, paste_accum_);
        }
    }
    return parse_buffered_event(input_buf_, in_bracketed_paste_, paste_accum_);
}

// ── Deterministic TestBackend ───────────────────────────────────────────────

TestBackend::TestBackend(std::uint16_t cols, std::uint16_t rows)
    : cols_(cols), rows_(rows), last_buffer_({0, 0, cols, rows}) {}

bool TestBackend::enter(std::string*) {
    return true;
}

void TestBackend::leave() {}

bool TestBackend::present(const Buffer& buf, std::optional<std::pair<std::uint16_t, std::uint16_t>> cursor) {
    last_buffer_ = buf;
    last_cursor_ = cursor;
    ++present_count_;
    return true;
}

std::optional<TerminalEvent> TestBackend::poll_event(std::chrono::milliseconds) {
    if (queued_events_.empty()) {
        return std::nullopt;
    }
    TerminalEvent ev = std::move(queued_events_.front());
    queued_events_.erase(queued_events_.begin());
    return ev;
}

void TestBackend::resize(std::uint16_t cols, std::uint16_t rows) {
    cols_ = cols;
    rows_ = rows;
    last_buffer_.resize(Rect{0, 0, cols, rows});
}

void TestBackend::push_event(TerminalEvent ev) {
    queued_events_.push_back(std::move(ev));
}

} // namespace marmel::ui::tui
