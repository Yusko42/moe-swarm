#include "net/sse.hpp"

#include <boost/algorithm/cxx11/all_of.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <charconv>
#include <limits>
#include <stdexcept>

namespace swarm::net {
namespace {

[[nodiscard]] bool has_forbidden_field_char(std::string_view value) {
    return value.find_first_of("\r\n") != std::string_view::npos || value.find('\0') != std::string_view::npos;
}

[[nodiscard]] std::string normalize_newlines(std::string_view data) {
    std::string normalized;
    normalized.reserve(data.size());
    for (std::size_t index = 0; index < data.size(); ++index) {
        const char ch = data[index];
        if (ch == '\r') {
            if (index + 1 < data.size() && data[index + 1] == '\n') {
                ++index;
            }
            normalized.push_back('\n');
        } else {
            normalized.push_back(ch);
        }
    }
    return normalized;
}

[[nodiscard]] bool fits_line(std::string_view line, SseLimits limits) {
    return static_cast<types::Bytes>(line.size()) <= limits.max_line_bytes;
}

struct Field {
    std::string_view name;
    std::string_view value;
};

[[nodiscard]] std::error_code append_field(std::string& out, Field field, SseLimits limits) {
    std::string line;
    line.reserve(field.name.size() + 2 + field.value.size() + 1);
    line.append(field.name);
    line.append(": ");
    line.append(field.value);
    line.push_back('\n');
    if (!fits_line(line, limits)) {
        return make_error_code(NetErrc::sse_too_large);
    }
    out.append(line);
    return {};
}

[[nodiscard]] std::error_code build_event(const SseEvent& event, SseLimits limits, std::string& out) {
    out.clear();
    if (has_forbidden_field_char(event.id) || has_forbidden_field_char(event.event)) {
        return make_error_code(NetErrc::invalid_argument);
    }
    if (limits.max_event_bytes == 0) {
        return make_error_code(NetErrc::sse_too_large);
    }

    if (!event.id.empty()) {
        if (const auto ec = append_field(out, {"id", event.id}, limits); ec) {
            return ec;
        }
    }
    if (!event.event.empty()) {
        if (const auto ec = append_field(out, {"event", event.event}, limits); ec) {
            return ec;
        }
    }
    if (event.retry_ms.has_value()) {
        if (const auto ec = append_field(out, {"retry", std::to_string(*event.retry_ms)}, limits); ec) {
            return ec;
        }
    }

    const auto normalized = normalize_newlines(event.data);
    std::size_t start = 0;
    while (true) {
        const auto newline = normalized.find('\n', start);
        const auto line = newline == std::string::npos ? std::string_view{normalized}.substr(start)
                                                       : std::string_view{normalized}.substr(start, newline - start);
        std::string data_line;
        if (line.empty()) {
            data_line = "data:\n";
        } else {
            data_line.reserve(6 + line.size() + 1);
            data_line.append("data: ");
            data_line.append(line);
            data_line.push_back('\n');
        }
        if (!fits_line(data_line, limits)) {
            return make_error_code(NetErrc::sse_too_large);
        }
        if (static_cast<types::Bytes>(out.size()) + static_cast<types::Bytes>(data_line.size()) >
            limits.max_event_bytes) {
            return make_error_code(NetErrc::sse_too_large);
        }
        out.append(data_line);
        if (newline == std::string::npos) {
            break;
        }
        start = newline + 1;
    }

    out.push_back('\n');
    if (static_cast<types::Bytes>(out.size()) > limits.max_event_bytes) {
        out.clear();
        return make_error_code(NetErrc::sse_too_large);
    }
    return {};
}

}  // namespace

std::string encode(const SseEvent& event) {
    std::string out;
    const SseLimits unlimited{std::numeric_limits<types::Bytes>::max(), std::numeric_limits<types::Bytes>::max()};
    const auto ec = build_event(event, unlimited, out);
    if (ec == make_error_code(NetErrc::invalid_argument)) {
        throw std::invalid_argument("SSE id/event contains CR, LF or NUL");
    }
    if (ec) {
        throw std::system_error(ec);
    }
    return out;
}

std::string encode_comment(std::string_view text) {
    std::string out;
    std::size_t start = 0;
    while (true) {
        const auto newline = text.find_first_of("\r\n", start);
        const auto line = newline == std::string_view::npos ? text.substr(start) : text.substr(start, newline - start);
        out.append(": ");
        out.append(line);
        out.push_back('\n');
        if (newline == std::string_view::npos) {
            break;
        }
        start = newline + 1;
        if (text[newline] == '\r' && start < text.size() && text[start] == '\n') {
            ++start;
        }
    }
    out.push_back('\n');
    return out;
}

std::error_code encode_event(const SseEvent& event, std::string& out, SseLimits limits) {
    std::string built;
    const auto ec = build_event(event, limits, built);
    if (ec) {
        out.clear();
        return ec;
    }
    out = std::move(built);
    return {};
}

SseParser::SseParser(SseLimits limits) : limits_(limits) {}

std::error_code SseParser::feed(std::string_view bytes) {
    const auto max_buffer = limits_.max_event_bytes + limits_.max_line_bytes * 2;
    const auto used = static_cast<types::Bytes>(buffer_.size());
    const auto incoming = static_cast<types::Bytes>(bytes.size());
    if (incoming > max_buffer || used > max_buffer - incoming) {
        return make_error_code(NetErrc::sse_too_large);
    }
    buffer_.append(bytes);
    return {};
}

std::string_view SseParser::strip_bom() {
    static constexpr std::string_view bom = "\xEF\xBB\xBF";
    if (!at_start_) {
        return buffer_;
    }
    if (buffer_.size() < bom.size()) {
        if (bom.substr(0, buffer_.size()) == buffer_) {
            return {};  // wait for the rest of a possible BOM
        }
        at_start_ = false;
        return buffer_;
    }
    if (buffer_.starts_with(bom)) {
        buffer_.erase(0, bom.size());
    }
    at_start_ = false;
    return buffer_;
}

bool SseParser::process_line(std::string_view line, SseEvent& out, std::error_code& ec) {
    if (line.empty()) {
        if (!has_data_) {
            event_type_.clear();
            return false;
        }
        out.id = last_event_id_;
        out.event = event_type_.empty() ? "message" : event_type_;
        out.data = data_;
        if (!out.data.empty() && out.data.back() == '\n') {
            out.data.pop_back();
        }
        out.retry_ms = retry_ms_;
        data_.clear();
        event_type_.clear();
        has_data_ = false;
        return true;
    }

    if (line.front() == ':') {
        return false;  // comment
    }

    std::string_view field = line;
    std::string_view value;
    if (const auto colon = line.find(':'); colon != std::string_view::npos) {
        field = line.substr(0, colon);
        value = line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ') {
            value.remove_prefix(1);
        }
    }

    if (field == "data") {
        const auto required = static_cast<types::Bytes>(value.size()) + 1;
        if (required > limits_.max_event_bytes ||
            static_cast<types::Bytes>(data_.size()) > limits_.max_event_bytes - required) {
            ec = make_error_code(NetErrc::sse_too_large);
            return false;
        }
        data_.append(value);
        data_.push_back('\n');
        has_data_ = true;
    } else if (field == "event") {
        event_type_ = std::string{value};
    } else if (field == "id") {
        if (value.find('\0') == std::string_view::npos) {
            last_event_id_ = std::string{value};
        }
    } else if (field == "retry") {
        if (!value.empty() && boost::algorithm::all_of(value, boost::algorithm::is_digit())) {
            std::uint32_t parsed = 0;
            const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == value.data() + value.size()) {
                retry_ms_ = parsed;
            }
        }
    }
    return false;
}

bool SseParser::next(SseEvent& out, std::error_code& ec) {
    ec.clear();
    while (true) {
        const auto view = strip_bom();
        if (view.empty()) {
            return false;
        }

        const auto newline = view.find_first_of("\r\n");
        if (newline == std::string_view::npos) {
            return false;
        }
        if (view[newline] == '\r' && newline + 1 == view.size() && newline > 0) {
            return false;  // possible CRLF split across feeds after a non-empty line
        }

        const bool crlf = view[newline] == '\r' && newline + 1 < view.size() && view[newline + 1] == '\n';
        const std::size_t ending = crlf ? 2 : 1;
        if (static_cast<types::Bytes>(newline) > limits_.max_line_bytes) {
            ec = make_error_code(NetErrc::sse_too_large);
            return false;
        }

        const std::string line{view.substr(0, newline)};
        buffer_.erase(0, newline + ending);

        if (process_line(line, out, ec)) {
            return true;
        }
        if (ec) {
            return false;
        }
    }
}

void SseParser::reset() {
    buffer_.clear();
    data_.clear();
    event_type_.clear();
    last_event_id_.clear();
    retry_ms_.reset();
    has_data_ = false;
    at_start_ = true;
}

}  // namespace swarm::net
