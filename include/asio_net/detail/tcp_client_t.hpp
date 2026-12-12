#pragma once

#include "noncopyable.hpp"
#include "tcp_channel_t.hpp"

namespace asio_net {
namespace detail {

template <socket_type T>
class tcp_client_t : public tcp_channel_t<T> {
 public:
  explicit tcp_client_t(asio::io_context& io_context, tcp_config config = {})
      : tcp_channel_t<T>(socket_, config),
        io_context_(io_context),
#ifdef ASIO_NET_ENABLE_SSL
        ssl_context_{},
#endif
        socket_(io_context) {}

#ifdef ASIO_NET_ENABLE_SSL
  explicit tcp_client_t(asio::io_context& io_context, asio::ssl::context& ssl_context, tcp_config config = {})
      : tcp_channel_t<T>(config),
        io_context_(io_context),
        ssl_context_(ssl_context),
        socket_(std::make_shared<typename socket_impl<T>::socket>(io_context, ssl_context)) {
    this->set_socket(*socket_, socket_);
  }
#endif

  ~tcp_client_t() {
    this->is_alive_.reset();
    if (reconnect_timer_) reconnect_timer_->cancel();
    this->close_socket();
  }

  /**
   * connect to server
   *
   * @param host A string identifying a location. May be a descriptive name or a numeric address string.
   * @param port The port to open.
   */
  void open(std::string host, uint16_t port) {
    open_ = [this, host = std::move(host), port] {
      do_open(host, port, ++open_generation_);
    };
    open_();
  }

  /**
   * connect to domain socket
   *
   * @param endpoint e.g. /tmp/foobar
   */
  void open(std::string endpoint) {
    open_ = [this, endpoint = std::move(endpoint)] {
      do_open(endpoint, ++open_generation_);
    };
    open_();
  }

  void close(bool need_reconnect = false) {
    ++open_generation_;
    if (!need_reconnect) {
      cancel_reconnect();
    }
    tcp_channel_t<T>::close();
  }

  void set_reconnect(uint32_t ms) {
    reconnect_ms_ = ms;
    reconnect_timer_ = std::make_unique<asio::steady_timer>(io_context_);
  }

  void cancel_reconnect() {
    if (reconnect_timer_) {
      reconnect_timer_->cancel();
      reconnect_timer_ = nullptr;
    }
  }

  void check_reconnect() {
    if (!is_open && reconnect_timer_) {
      auto generation = open_generation_;
      reconnect_timer_->expires_after(std::chrono::milliseconds(reconnect_ms_));
      reconnect_timer_->async_wait([this, alive = std::weak_ptr<void>(this->is_alive_), generation](const asio::error_code& ec) {
        if (alive.expired()) return;
        if (!is_current_open(generation)) return;
        if (is_open) return;
        if (!ec) {
          ASIO_NET_LOGD("reconnect...");
          open_();
        }
      });
    }
  }

  void run() {
    auto work = asio::make_work_guard(io_context_);
    io_context_.run();
  }

  void stop() {
    close();
    io_context_.stop();
  }

 private:
  bool is_current_open(uint32_t generation) const {
    return generation == open_generation_;
  }

#ifdef ASIO_NET_ENABLE_SSL
  template <socket_type U = T, typename std::enable_if<U == socket_type::ssl, int>::type = 0>
  void reset_ssl_socket() {
    if (!need_reset_ssl_) return;
    need_reset_ssl_ = false;
    this->close_socket();
    socket_ = std::make_shared<typename socket_impl<T>::socket>(io_context_, ssl_context_);
    this->set_socket(*socket_, socket_);
  }

  template <socket_type U = T, typename std::enable_if<U != socket_type::ssl, int>::type = 0>
  void reset_ssl_socket() {}
#else
  void reset_ssl_socket() {}
#endif

  void do_open(const std::string& host, uint16_t port, uint32_t generation) {
    static_assert(T == socket_type::normal || T == socket_type::ssl, "");
    auto resolver = std::make_unique<typename socket_impl<T>::resolver>(io_context_);
    auto rp = resolver.get();
    rp->async_resolve(host, std::to_string(port),
                      [this, resolver = std::move(resolver), alive = std::weak_ptr<void>(this->is_alive_), generation](
                          const std::error_code& ec, const typename socket_impl<T>::resolver::results_type& endpoints) mutable {
                        if (alive.expired()) return;
                        if (!is_current_open(generation)) return;
                        if (!ec) {
                          reset_ssl_socket();
                          asio::async_connect(
                              tcp_channel_t<T>::get_socket(), endpoints,
                              [this, alive = std::move(alive), socket_keeper = this->socket_keeper(), generation](
                                  const std::error_code& ec, const typename socket_impl<T>::endpoint&) {
                                (void)socket_keeper;
                                if (alive.expired()) return;
                                if (!is_current_open(generation)) return;
                                async_connect_handler<T>(ec, generation);
                              });
                        } else {
                          tcp_channel_t<T>::close_socket();  // release resource
                          auto callback = detail::hold_callback(on_open_failed);
                          if (callback) callback(ec);
                          if (alive.expired() || !is_current_open(generation)) return;
                          check_reconnect();
                        }
                      });
  }

  void do_open(const std::string& endpoint, uint32_t generation) {
    static_assert(T == socket_type::domain, "");
    socket_.async_connect(typename socket_impl<T>::endpoint(endpoint),
                          [this, alive = std::weak_ptr<void>(this->is_alive_), generation](const std::error_code& ec) {
                            if (alive.expired()) return;
                            if (!is_current_open(generation)) return;
                            async_connect_handler<socket_type::domain>(ec, generation);
                          });
  }

  template <socket_type>
  void async_connect_handler(const std::error_code& ec, uint32_t generation);

 public:
  std::function<void()> on_open;
  std::function<void(std::error_code)> on_open_failed;
  std::function<void()> on_close;

 public:
  bool is_open = false;

 private:
  asio::io_context& io_context_;
#ifdef ASIO_NET_ENABLE_SSL
  typename std::conditional<T == socket_type::ssl, asio::ssl::context&, uint8_t>::type ssl_context_;
  typename std::conditional<T == socket_type::ssl, std::shared_ptr<typename socket_impl<T>::socket>, typename socket_impl<T>::socket>::type socket_;
  bool need_reset_ssl_ = false;
#else
  typename socket_impl<T>::socket socket_;
#endif
  std::unique_ptr<asio::steady_timer> reconnect_timer_;
  uint32_t reconnect_ms_ = 0;
  uint32_t open_generation_ = 0;
  std::function<void()> open_;
};

template <>
template <>
inline void tcp_client_t<socket_type::normal>::async_connect_handler<socket_type::normal>(const std::error_code& ec, uint32_t generation) {
  auto alive = std::weak_ptr<void>(this->is_alive_);
  if (!is_current_open(generation)) return;
  if (!ec) {
    this->init_socket();
    tcp_channel_t<socket_type::normal>::on_close = [this, alive] {
      if (!is_open) return;
      is_open = false;
      auto callback = detail::hold_callback(tcp_client_t::on_close);
      if (callback) callback();
      if (!alive.expired()) check_reconnect();
    };
    is_open = true;
    auto callback = detail::hold_callback(on_open);
    if (callback) callback();
    if (alive.expired() || !is_current_open(generation) || !is_open) return;
    if (reconnect_timer_) {
      reconnect_timer_->cancel();
    }
    this->do_read_start();
  } else {
    auto callback = detail::hold_callback(on_open_failed);
    if (callback) callback(ec);
    if (alive.expired() || !is_current_open(generation)) return;
    check_reconnect();
  }
}

template <>
template <>
inline void tcp_client_t<socket_type::domain>::async_connect_handler<socket_type::domain>(const std::error_code& ec, uint32_t generation) {
  auto alive = std::weak_ptr<void>(this->is_alive_);
  if (!is_current_open(generation)) return;
  if (!ec) {
    this->init_socket();
    tcp_channel_t<socket_type::domain>::on_close = [this, alive] {
      if (!is_open) return;
      is_open = false;
      auto callback = detail::hold_callback(tcp_client_t::on_close);
      if (callback) callback();
      if (!alive.expired()) check_reconnect();
    };
    is_open = true;
    auto callback = detail::hold_callback(on_open);
    if (callback) callback();
    if (alive.expired() || !is_current_open(generation) || !is_open) return;
    if (reconnect_timer_) {
      reconnect_timer_->cancel();
    }
    this->do_read_start();
  } else {
    auto callback = detail::hold_callback(on_open_failed);
    if (callback) callback(ec);
    if (alive.expired() || !is_current_open(generation)) return;
    check_reconnect();
  }
}

#ifdef ASIO_NET_ENABLE_SSL
template <>
template <>
inline void tcp_client_t<socket_type::ssl>::async_connect_handler<socket_type::ssl>(const std::error_code& ec, uint32_t generation) {
  auto alive = std::weak_ptr<void>(this->is_alive_);
  if (!is_current_open(generation)) return;
  if (!ec) {
    this->init_socket();
    need_reset_ssl_ = true;
    socket_->async_handshake(
        asio::ssl::stream_base::client, [this, alive, socket_keeper = this->socket_keeper(), generation](const std::error_code& error) {
          (void)socket_keeper;
          if (alive.expired()) return;
          if (!is_current_open(generation)) return;
          if (!error) {
            tcp_channel_t<socket_type::ssl>::on_close = [this, alive] {
              if (!is_open) return;
              is_open = false;
              auto callback = detail::hold_callback(tcp_client_t::on_close);
              if (callback) callback();
              if (!alive.expired()) check_reconnect();
            };
            is_open = true;
            auto callback = detail::hold_callback(on_open);
            if (callback) callback();
            if (alive.expired() || !is_current_open(generation) || !is_open) return;
            if (reconnect_timer_) {
              reconnect_timer_->cancel();
            }
            this->do_read_start();
          } else {
            tcp_channel_t<socket_type::ssl>::close_socket();
            auto callback = detail::hold_callback(on_open_failed);
            if (callback) callback(error);
            if (alive.expired() || !is_current_open(generation)) return;
            check_reconnect();
          }
        });
  } else {
    auto callback = detail::hold_callback(on_open_failed);
    if (callback) callback(ec);
    if (alive.expired() || !is_current_open(generation)) return;
    check_reconnect();
  }
}
#endif

}  // namespace detail
}  // namespace asio_net
