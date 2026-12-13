#include "common/http_client.h"

#include "common/url.h"

#include <asio.hpp>
#include <asio/ssl.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace liveness {
namespace {

using asio::ip::tcp;

std::string lowercase(std::string_view value) {
  std::string result(value);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return result;
}

std::string trim(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
  return std::string(value);
}

bool validHeaderName(const std::string& name) {
  if (name.empty()) return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char c) {
    if (std::isalnum(c) != 0) return true;
    switch (c) {
      case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
      case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
      default:
        return false;
    }
  });
}

bool hasHeader(const HttpRequest& request, std::string_view name) {
  return std::any_of(request.headers.begin(), request.headers.end(), [&](const auto& header) {
    return lowercase(header.first) == name;
  });
}

Result<std::string> buildRequestText(const HttpRequest& request, const ParsedUrl& url) {
  if (request.method != "GET" && request.method != "POST") {
    return fail<std::string>(ErrorCode::invalid_argument,
                             "only GET and POST methods are supported");
  }
  for (const auto& [name, value] : request.headers) {
    if (!validHeaderName(name) || value.find_first_of("\r\n") != std::string::npos) {
      return fail<std::string>(ErrorCode::invalid_argument,
                               "invalid HTTP request header");
    }
    const auto lower_name = lowercase(name);
    if (lower_name == "host") {
      return fail<std::string>(ErrorCode::invalid_argument,
                               "the Host header is derived from the URL and cannot be overridden");
    }
    if (lower_name == "content-length") {
      return fail<std::string>(ErrorCode::invalid_argument,
                               "Content-Length is derived from the request body");
    }
  }
  std::string host = url.ipv6 ? "[" + url.host + "]" : url.host;
  if ((url.tls && url.port != "443") || (!url.tls && url.port != "80")) host += ":" + url.port;
  std::string output = request.method + " " + url.target + " HTTP/1.1\r\nHost: " + host +
                       "\r\nConnection: close\r\n";
  if (!hasHeader(request, "user-agent")) output += "User-Agent: livenessd/0.1\r\n";
  if (!hasHeader(request, "accept")) output += "Accept: */*\r\n";
  for (const auto& [name, value] : request.headers) output += name + ": " + value + "\r\n";
  if (!request.body.empty() || request.method == "POST") {
    output += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
  }
  output += "\r\n";
  output += request.body;
  return output;
}

struct Deadline {
  asio::steady_timer timer;
  std::function<void()> cancel;
  bool timed_out{false};

  explicit Deadline(asio::io_context& io, std::uint32_t timeout_ms) : timer(io) {
    timer.expires_after(std::chrono::milliseconds(timeout_ms));
  }
};

template <typename Stream>
class Exchange : public std::enable_shared_from_this<Exchange<Stream>> {
 public:
  Exchange(asio::io_context& io, Stream stream, const HttpRequest& request, std::string request_text,
           Deadline& deadline, HttpResponse& response, std::string& transport_error,
           ErrorCode& transport_error_code)
      : stream_(std::move(stream)), request_(request), request_text_(std::move(request_text)),
        deadline_(deadline), response_(response), transport_error_(transport_error),
        transport_error_code_(transport_error_code) {
    (void)io;
  }

  Stream& stream() { return stream_; }

  void transportError(ErrorCode code, const std::string& error) { fail(code, error); }

  void start() {
    auto self = this->shared_from_this();
    deadline_.cancel = [weak = std::weak_ptr<Exchange<Stream>>(self)] {
      if (auto locked = weak.lock()) {
        asio::error_code ignored;
        locked->stream_.lowest_layer().close(ignored);
      }
    };
    asio::async_write(stream_, asio::buffer(request_text_),
                      [self](const asio::error_code& ec, std::size_t) {
                        if (ec) self->fail(ErrorCode::unavailable, "HTTP write failed: " + ec.message());
                        else self->readSome();
                      });
  }

 private:
  enum class ChunkState { size, data, data_crlf, trailers, done };

  void fail(ErrorCode code, const std::string& error) {
    if (finished_) return;
    if (deadline_.timed_out) {
      transport_error_code_ = ErrorCode::timeout;
      transport_error_ = "HTTP request timed out after " +
                         std::to_string(request_.timeout_ms) + " ms";
    } else {
      transport_error_code_ = code;
      transport_error_ = error;
    }
    finish();
  }

  void finish() {
    if (finished_) return;
    finished_ = true;
    asio::error_code ignored;
    deadline_.timer.cancel();
    deadline_.cancel = {};
    stream_.lowest_layer().close(ignored);
  }

  void readSome() {
    if (finished_) return;
    auto self = this->shared_from_this();
    stream_.async_read_some(asio::buffer(read_buffer_),
                            [self](const asio::error_code& ec, std::size_t size) {
                              self->onRead(ec, size);
                            });
  }

  void onRead(const asio::error_code& ec, std::size_t size) {
    if (finished_) return;
    if (deadline_.timed_out) {
      fail(ErrorCode::timeout, "timeout");
      return;
    }
    if (size != 0) {
      if (!headers_complete_) {
        input_.append(read_buffer_.data(), size);
        const auto end = input_.find("\r\n\r\n");
        if (end == std::string::npos) {
          if (input_.size() > request_.max_response_header_bytes) {
            fail(ErrorCode::protocol_error, "HTTP response headers exceed the configured limit");
            return;
          }
        } else {
          const std::size_t header_size = end + 4;
          if (header_size > request_.max_response_header_bytes) {
            fail(ErrorCode::protocol_error, "HTTP response headers exceed the configured limit");
            return;
          }
          std::string leftover = input_.substr(header_size);
          input_.resize(end);
          if (!parseHeaders()) return;
          input_ = std::move(leftover);
          if (finished_) return;
          if (chunked_) {
            if (!processChunks()) return;
          } else if (!processFixedBody()) {
            return;
          }
        }
      } else if (!chunked_) {
        input_.append(read_buffer_.data(), size);
        if (!processFixedBody()) return;
      } else {
        input_.append(read_buffer_.data(), size);
        if (!processChunks()) return;
      }
    }
    if (finished_) return;
    if (ec) {
      if (deadline_.timed_out) {
        fail(ErrorCode::timeout, "timeout");
      } else if ((ec == asio::error::eof || ec == asio::ssl::error::stream_truncated) && headers_complete_ &&
                 !chunked_ && !content_length_.has_value()) {
        finish();
      } else if (ec == asio::error::operation_aborted && transport_error_.empty()) {
        fail(ErrorCode::unavailable, "HTTP read was cancelled");
      } else {
        fail(ErrorCode::unavailable, "HTTP read failed: " + ec.message());
      }
      return;
    }
    readSome();
  }

  bool parseHeaders() {
    std::string_view block(input_);
    const auto line_end = block.find("\r\n");
    if (line_end == std::string_view::npos) {
      fail(ErrorCode::protocol_error, "malformed HTTP status line");
      return false;
    }
    const std::string_view status_line = block.substr(0, line_end);
    if (status_line.size() < 12 || status_line.substr(0, 5) != "HTTP/" || status_line[8] != ' ') {
      fail(ErrorCode::protocol_error, "malformed HTTP status line");
      return false;
    }
    int status = 0;
    const auto status_result = std::from_chars(status_line.data() + 9, status_line.data() + 12, status);
    if (status_result.ec != std::errc{} || status_result.ptr != status_line.data() + 12 || status < 100 ||
        status > 999) {
      fail(ErrorCode::protocol_error, "malformed HTTP status code");
      return false;
    }
    if (status >= 100 && status < 200) {
      fail(ErrorCode::protocol_error, "interim HTTP responses are not supported");
      return false;
    }
    response_.status_code = status;
    if (status_line.size() > 13) response_.reason = std::string(status_line.substr(13));
    block.remove_prefix(line_end + 2);
    while (!block.empty()) {
      const auto end = block.find("\r\n");
      const std::string_view line = block.substr(0, end);
      if (line.empty()) break;
      const auto colon = line.find(':');
      if (colon == std::string_view::npos || colon == 0) {
        fail(ErrorCode::protocol_error, "malformed HTTP response header");
        return false;
      }
      response_.headers.emplace_back(std::string(line.substr(0, colon)), trim(line.substr(colon + 1)));
      if (end == std::string_view::npos) break;
      block.remove_prefix(end + 2);
    }

    headers_complete_ = true;
    for (const auto& [name, value] : response_.headers) {
      const std::string lower_name = lowercase(name);
      if (lower_name == "transfer-encoding" && lowercase(value).find("chunked") != std::string::npos) {
        chunked_ = true;
      }
      if (lower_name == "content-length") {
        unsigned long long length = 0;
        const std::string cleaned = trim(value);
        const auto result = std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), length);
        if (result.ec != std::errc{} || result.ptr != cleaned.data() + cleaned.size()) {
          fail(ErrorCode::protocol_error, "invalid Content-Length response header");
          return false;
        }
        if (content_length_.has_value() && *content_length_ != length) {
          fail(ErrorCode::protocol_error, "conflicting Content-Length response headers");
          return false;
        }
        content_length_ = length;
      }
    }
    if (chunked_ && content_length_.has_value()) {
      fail(ErrorCode::protocol_error, "response contains both Transfer-Encoding and Content-Length");
      return false;
    }
    if ((status >= 100 && status < 200) || status == 204 || status == 304 || request_.method == "HEAD") {
      finish();
      return true;
    }
    if (request_.max_response_body_bytes == 0) {
      response_.body_truncated = chunked_ || (content_length_.has_value() && *content_length_ > 0);
      finish();
    } else if (chunked_) {
      chunk_state_ = ChunkState::size;
    } else if (content_length_.has_value() && *content_length_ == 0) {
      finish();
    }
    return true;
  }

  bool processFixedBody() {
    const std::size_t limit = request_.max_response_body_bytes;
    const std::size_t remaining = limit - std::min(limit, response_.body.size());
    const std::size_t copied = std::min(remaining, input_.size());
    response_.body.append(input_.data(), copied);
    const bool discarded = copied < input_.size();
    input_.clear();
    if (response_.body.size() >= limit || discarded) {
      response_.body_truncated = discarded || (content_length_.has_value() && *content_length_ > limit);
      finish();
      return true;
    }
    if (content_length_.has_value()) {
      if (*content_length_ > static_cast<unsigned long long>(std::numeric_limits<std::size_t>::max())) {
        fail(ErrorCode::protocol_error, "response Content-Length is too large");
        return false;
      }
      if (response_.body.size() == static_cast<std::size_t>(*content_length_)) {
        finish();
        return true;
      }
    }
    return true;
  }

  bool consumeCrlf() {
    if (input_.size() < 2) return true;
    if (input_.substr(0, 2) != "\r\n") {
      fail(ErrorCode::protocol_error, "malformed chunked response");
      return false;
    }
    input_.erase(0, 2);
    return true;
  }

  bool processChunks() {
    while (!finished_) {
      if (chunk_state_ == ChunkState::size) {
        const auto end = input_.find("\r\n");
        if (end == std::string::npos) {
          if (input_.size() > 8192) {
            fail(ErrorCode::protocol_error, "HTTP chunk-size line is too long");
            return false;
          }
          return true;
        }
        std::string_view line(input_.data(), end);
        const auto semicolon = line.find(';');
        if (semicolon != std::string_view::npos) line = line.substr(0, semicolon);
        unsigned long long chunk_size = 0;
        const auto result = std::from_chars(line.data(), line.data() + line.size(), chunk_size, 16);
        if (line.empty() || result.ec != std::errc{} || result.ptr != line.data() + line.size()) {
          fail(ErrorCode::protocol_error, "invalid HTTP chunk size");
          return false;
        }
        input_.erase(0, end + 2);
        chunk_remaining_ = chunk_size;
        chunk_state_ = chunk_size == 0 ? ChunkState::trailers : ChunkState::data;
      } else if (chunk_state_ == ChunkState::data) {
        if (input_.empty()) return true;
        const auto available = static_cast<unsigned long long>(input_.size());
        const auto wanted = std::min(chunk_remaining_, available);
        const std::size_t amount = static_cast<std::size_t>(wanted);
        const std::size_t remaining = request_.max_response_body_bytes -
                                      std::min(request_.max_response_body_bytes, response_.body.size());
        const std::size_t copied = std::min(remaining, amount);
        response_.body.append(input_.data(), copied);
        input_.erase(0, amount);
        chunk_remaining_ -= wanted;
        if (copied < amount || response_.body.size() >= request_.max_response_body_bytes) {
          response_.body_truncated = true;
          finish();
          return true;
        }
        if (chunk_remaining_ == 0) chunk_state_ = ChunkState::data_crlf;
      } else if (chunk_state_ == ChunkState::data_crlf) {
        if (!consumeCrlf()) return false;
        if (input_.size() < 2) return true;
        chunk_state_ = ChunkState::size;
      } else if (chunk_state_ == ChunkState::trailers) {
        const auto end = input_.find("\r\n");
        if (end == std::string::npos) {
          if (input_.size() > request_.max_response_header_bytes) {
            fail(ErrorCode::protocol_error, "HTTP trailers exceed the configured header limit");
            return false;
          }
          return true;
        }
        if (end == 0) {
          finish();
          return true;
        }
        if (input_.find(':') == std::string::npos || input_.find(':') > end) {
          fail(ErrorCode::protocol_error, "malformed HTTP trailer");
          return false;
        }
        input_.erase(0, end + 2);
      } else {
        finish();
        return true;
      }
    }
    return true;
  }

  Stream stream_;
  const HttpRequest& request_;
  std::string request_text_;
  Deadline& deadline_;
  HttpResponse& response_;
  std::string& transport_error_;
  ErrorCode& transport_error_code_;
  std::array<char, 8192> read_buffer_{};
  std::string input_;
  bool headers_complete_{false};
  bool chunked_{false};
  bool finished_{false};
  std::optional<unsigned long long> content_length_;
  unsigned long long chunk_remaining_{0};
  ChunkState chunk_state_{ChunkState::size};
};

}  // namespace

Result<HttpResponse> performHttpRequest(const HttpRequest& request) noexcept {
  try {
    if (request.timeout_ms == 0) {
      return fail<HttpResponse>(ErrorCode::invalid_argument,
                                "HTTP timeout_ms must be greater than zero");
    }
    if (request.max_response_header_bytes < 16) {
      return fail<HttpResponse>(ErrorCode::invalid_argument,
                                "HTTP response header limit is too small");
    }
    auto url = parseHttpUrl(request.url);
    if (!url) return std::unexpected(url.error());
    auto request_text = buildRequestText(request, *url);
    if (!request_text) return std::unexpected(request_text.error());

    HttpResponse response;
    std::string transport_error;
    ErrorCode transport_error_code = ErrorCode::internal;
    asio::io_context io;
    Deadline deadline(io, request.timeout_ms);
    tcp::resolver resolver(io);
    deadline.cancel = [&resolver] { resolver.cancel(); };
    bool resolved = false;
    Error resolve_error;
    tcp::resolver::results_type endpoints;
    resolver.async_resolve(url->host, url->port,
        [&](const asio::error_code& ec, tcp::resolver::results_type result) {
      if (ec) {
        if (!deadline.timed_out) {
          resolve_error = {ErrorCode::unavailable, "DNS resolution failed: " + ec.message()};
        }
      } else {
        endpoints = std::move(result);
        resolved = true;
      }
    });
    deadline.timer.async_wait([&](const asio::error_code& ec) {
      if (!ec) {
        deadline.timed_out = true;
        if (deadline.cancel) deadline.cancel();
      }
    });
    while (!resolved && resolve_error.message.empty() && !deadline.timed_out) io.run_one();
    if (!resolved || deadline.timed_out) {
      if (deadline.timed_out) {
        return fail<HttpResponse>(ErrorCode::timeout,
            "HTTP request timed out after " + std::to_string(request.timeout_ms) + " ms");
      }
      if (!resolve_error.message.empty()) return std::unexpected(resolve_error);
      return fail<HttpResponse>(ErrorCode::unavailable, "DNS resolution failed");
    }

    if (!url->tls) {
      tcp::socket socket(io);
      auto exchange = std::make_shared<Exchange<tcp::socket>>(
          io, std::move(socket), request, std::move(*request_text), deadline, response,
          transport_error, transport_error_code);
      deadline.cancel = [weak = std::weak_ptr<Exchange<tcp::socket>>(exchange)] {
        if (auto locked = weak.lock()) {
          asio::error_code ignored;
          locked->stream().lowest_layer().close(ignored);
        }
      };
      asio::async_connect(exchange->stream(), endpoints,
                          [exchange](const asio::error_code& ec, const tcp::endpoint&) {
                            if (ec) {
                              exchange->transportError(ErrorCode::unavailable,
                                  "HTTP connect failed: " + ec.message());
                            } else {
                              exchange->start();
                            }
                          });
    } else {
      asio::ssl::context context(asio::ssl::context::tls_client);
      asio::error_code ssl_error;
      context.set_default_verify_paths(ssl_error);
      if (ssl_error) {
        return fail<HttpResponse>(ErrorCode::internal,
            "failed to load system TLS trust roots: " + ssl_error.message());
      }
      asio::ssl::stream<tcp::socket> stream(io, context);
      if (request.verify_tls) {
        stream.set_verify_mode(asio::ssl::verify_peer, ssl_error);
        if (ssl_error) {
          return fail<HttpResponse>(ErrorCode::internal,
              "failed to configure TLS peer verification: " + ssl_error.message());
        }
        stream.set_verify_callback(asio::ssl::host_name_verification(url->host), ssl_error);
        if (ssl_error) {
          return fail<HttpResponse>(ErrorCode::internal,
              "failed to configure TLS hostname verification: " + ssl_error.message());
        }
      } else {
        stream.set_verify_mode(asio::ssl::verify_none, ssl_error);
      }
      asio::error_code address_error;
      const auto address = asio::ip::make_address(url->host, address_error);
      (void)address;
      if (address_error && SSL_set_tlsext_host_name(stream.native_handle(), url->host.c_str()) != 1) {
        return fail<HttpResponse>(ErrorCode::internal, "failed to set TLS SNI hostname");
      }
      using SslStream = asio::ssl::stream<tcp::socket>;
      auto exchange = std::make_shared<Exchange<SslStream>>(
          io, std::move(stream), request, std::move(*request_text), deadline, response,
          transport_error, transport_error_code);
      deadline.cancel = [weak = std::weak_ptr<Exchange<SslStream>>(exchange)] {
        if (auto locked = weak.lock()) {
          asio::error_code ignored;
          locked->stream().lowest_layer().close(ignored);
        }
      };
      asio::async_connect(exchange->stream().lowest_layer(), endpoints,
                          [exchange](const asio::error_code& ec, const tcp::endpoint&) {
                            if (ec) {
                              exchange->transportError(ErrorCode::unavailable,
                                  "HTTPS connect failed: " + ec.message());
                            } else {
                              exchange->stream().async_handshake(asio::ssl::stream_base::client,
                                  [exchange](const asio::error_code& handshake_error) {
                                    if (handshake_error) {
                                      exchange->transportError(ErrorCode::unavailable,
                                          "TLS handshake failed: " + handshake_error.message());
                                    } else {
                                      exchange->start();
                                    }
                                  });
                            }
                          });
    }

    io.run();
    if (deadline.timed_out) {
      return fail<HttpResponse>(ErrorCode::timeout,
          "HTTP request timed out after " + std::to_string(request.timeout_ms) + " ms");
    }
    if (!transport_error.empty()) {
      return std::unexpected(Error{transport_error_code, transport_error});
    }
    if (response.status_code == 0) {
      return fail<HttpResponse>(ErrorCode::unavailable,
                                "HTTP connection or TLS negotiation failed");
    }
    return response;
  } catch (const std::exception& e) {
    return fail<HttpResponse>(ErrorCode::internal,
                              std::string("HTTP request failed: ") + e.what());
  } catch (...) {
    return fail<HttpResponse>(ErrorCode::internal,
                              "HTTP request failed with an unknown error");
  }
}

}  // namespace liveness
