#include "net/error.hpp"

#include <boost/asio/error.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/http/error.hpp>

namespace swarm::net {
namespace {

class NetErrorCategory final : public std::error_category {
   public:
    [[nodiscard]] const char* name() const noexcept override { return "swarm.net"; }

    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<NetErrc>(value)) {
            case NetErrc::timeout:
                return "operation timed out";
            case NetErrc::closed:
                return "connection closed";
            case NetErrc::cancelled:
                return "operation cancelled";
            case NetErrc::resolve_failed:
                return "name resolution failed";
            case NetErrc::connect_failed:
                return "connection failed";
            case NetErrc::address_in_use:
                return "address already in use";
            case NetErrc::permission_denied:
                return "permission denied";
            case NetErrc::invalid_argument:
                return "invalid argument";
            case NetErrc::body_too_large:
                return "message body too large";
            case NetErrc::header_too_large:
                return "message headers too large";
            case NetErrc::malformed_message:
                return "malformed HTTP message";
            case NetErrc::unsupported_version:
                return "unsupported HTTP version";
            case NetErrc::unsupported_encoding:
                return "unsupported content encoding";
            case NetErrc::too_many_connections:
                return "too many connections";
            case NetErrc::rate_limited:
                return "rate limit exceeded";
            case NetErrc::stream_closed:
                return "stream closed";
            case NetErrc::sse_too_large:
                return "SSE line or event too large";
            case NetErrc::backpressure_overflow:
                return "backpressure queue overflow";
        }
        return "unknown network error";
    }
};

}  // namespace

const std::error_category& net_category() noexcept {
    static const NetErrorCategory category;
    return category;
}

std::error_code make_error_code(NetErrc error) noexcept { return {static_cast<int>(error), net_category()}; }

std::error_code from_boost(const boost::system::error_code& error) noexcept {
    if (!error) {
        return {};
    }
    if (error == boost::asio::error::operation_aborted) {
        return make_error_code(NetErrc::cancelled);
    }
    if (error == boost::asio::error::eof || error == boost::asio::error::connection_reset ||
        error == boost::asio::error::broken_pipe || error == boost::asio::error::not_connected) {
        return make_error_code(NetErrc::closed);
    }
    if (error == boost::asio::error::timed_out || error == boost::beast::error::timeout) {
        return make_error_code(NetErrc::timeout);
    }
    if (error == boost::asio::error::address_in_use) {
        return make_error_code(NetErrc::address_in_use);
    }
    if (error == boost::asio::error::access_denied) {
        return make_error_code(NetErrc::permission_denied);
    }
    if (error == boost::beast::http::error::body_limit) {
        return make_error_code(NetErrc::body_too_large);
    }
    if (error == boost::beast::http::error::header_limit ||
        error == boost::beast::http::error::header_field_name_too_large) {
        return make_error_code(NetErrc::header_too_large);
    }
    if (error == boost::beast::http::error::bad_line_ending || error == boost::beast::http::error::bad_method ||
        error == boost::beast::http::error::bad_target || error == boost::beast::http::error::bad_version ||
        error == boost::beast::http::error::bad_status || error == boost::beast::http::error::bad_reason ||
        error == boost::beast::http::error::bad_field || error == boost::beast::http::error::bad_value ||
        error == boost::beast::http::error::bad_content_length ||
        error == boost::beast::http::error::bad_transfer_encoding || error == boost::beast::http::error::bad_chunk ||
        error == boost::beast::http::error::bad_chunk_extension || error == boost::beast::http::error::bad_obs_fold ||
        error == boost::beast::http::error::multiple_content_length) {
        return make_error_code(NetErrc::malformed_message);
    }
    return {error.value(), std::system_category()};
}

}  // namespace swarm::net
