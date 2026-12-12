#pragma once

#include <array>
#include <deque>
#include <memory>
#include <utility>

#include "asio.hpp"

#include "../config.hpp"
#include "callback.hpp"
#include "log.h"
#include "message.hpp"
#include "noncopyable.hpp"
#include "socket_type.hpp"

namespace asio_net {
namespace detail {

template <socket_type T>
class tcp_channel_t : private noncopyable {
 public:
  tcp_channel_t(typename socket_impl<T>::socket& socket, tcp_config config) : socket_(&socket), config_(config) {
    config_.init();
    ASIO_NET_LOGD("tcp_channel: %p", this);
  }

  ~tcp_channel_t() {
    ASIO_NET_LOGD("~tcp_channel: %p", this);
  }

 protected:
  explicit tcp_channel_t(tcp_config config) : config_(config) {
    config_.init();
    ASIO_NET_LOGD("tcp_channel: %p", this);
  }

  void set_socket(typename socket_impl<T>::socket& socket, std::shared_ptr<void> keeper = nullptr) {
    socket_ = &socket;
    socket_keeper_ = std::move(keeper);
  }

  std::shared_ptr<void> socket_keeper() const {
    return socket_keeper_;
  }

  void init_socket() {
    if (config_.socket_send_buffer_size != UINT32_MAX) {
      asio::socket_base::send_buffer_size option(config_.socket_send_buffer_size);
      get_socket().set_option(option);
    }
    if (config_.socket_recv_buffer_size != UINT32_MAX) {
      asio::socket_base::receive_buffer_size option(config_.socket_recv_buffer_size);
      get_socket().set_option(option);
    }
  }

  inline auto& get_socket() const {
    return socket_->lowest_layer();
  }

  inline void close_socket() const {
    if (!socket_) return;
    asio::error_code ec;
    get_socket().close(ec);
  }

 public:
  /**
   * async send message
   * 1. will close if error occur, e.g. msg.size() > max_body_size
   * 2. will block wait if send buffer > max_send_buffer_size
   * 3. not threadsafe, only can be used on io_context thread
   *
   * @param msg string or binary data. Empty messages are rejected in auto_pack mode.
   * @return true when accepted for sending; delivery is asynchronous
   */
  bool send(std::string msg) {
    return do_write(std::move(msg), false);
  }

  /**
   * close socket
   * will trigger @see`on_close` if opened
   */
  void close() {
    do_close();
  }

  bool is_open() const {
    return get_socket().is_open();
  }

  typename socket_impl<T>::endpoint local_endpoint() {
    return get_socket().local_endpoint();
  }

  typename socket_impl<T>::endpoint remote_endpoint() {
    return get_socket().remote_endpoint();
  }

 protected:
  void do_read_start(std::shared_ptr<tcp_channel_t> self = nullptr) {
    // The operation owns its buffer until completion, including cancellation
    // after close() or destruction of the channel.
    auto read_msg = std::make_shared<detail::message>();
    if (config_.auto_pack) {
      do_read_header(std::move(self), std::move(read_msg));
    } else {
      read_msg->body.resize(config_.max_body_size);
      do_read_data(std::move(self), std::move(read_msg));
    }
  }

 private:
  void do_read_header(std::shared_ptr<tcp_channel_t> self, std::shared_ptr<detail::message> read_msg) {
    const auto buffer = asio::buffer(&read_msg->length, sizeof(read_msg->length));
    asio::async_read(
        *socket_, buffer,
        [this, self = std::move(self), read_msg = std::move(read_msg), alive = std::weak_ptr<void>(this->io_alive_),
         socket_keeper = socket_keeper_](const std::error_code& ec, std::size_t size) mutable {
          (void)socket_keeper;
          if (alive.expired()) return;

          if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            do_close();
            return;
          } else if (ec || size == 0) {
            ASIO_NET_LOGD("do_read_header: %s, size: %zu", ec.message().c_str(), size);
            do_close();
            return;
          }

          if (read_msg->length <= config_.max_body_size) {
            do_read_body(std::move(self), std::move(read_msg));
          } else {
            ASIO_NET_LOGE("read: body size=%u > max_body_size=%u", read_msg->length, config_.max_body_size);
            do_close();
          }
        });
  }

  void do_read_body(std::shared_ptr<tcp_channel_t> self, std::shared_ptr<detail::message> read_msg) {
    read_msg->body.resize(read_msg->length);
    const auto buffer = asio::buffer(read_msg->body);
    asio::async_read(
        *socket_, buffer,
        [this, self = std::move(self), read_msg = std::move(read_msg), alive = std::weak_ptr<void>(this->io_alive_),
         socket_keeper = socket_keeper_](const std::error_code& ec, std::size_t size) mutable {
          (void)socket_keeper;
          if (alive.expired()) return;

          if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            do_close();
            return;
          } else if (ec || size == 0) {
            ASIO_NET_LOGD("do_read_body: %s, size: %zu", ec.message().c_str(), size);
            do_close();
            return;
          }

          auto msg = std::move(read_msg->body);
          read_msg->clear();
          auto callback = detail::hold_callback(on_data);
          if (callback) callback(std::move(msg));
          if (!alive.expired()) do_read_header(std::move(self), std::move(read_msg));
        });
  }

  void do_read_data(std::shared_ptr<tcp_channel_t> self, std::shared_ptr<detail::message> read_msg) {
    const auto buffer = asio::buffer(read_msg->body);
    socket_->async_read_some(buffer, [this, self = std::move(self), read_msg = std::move(read_msg), alive = std::weak_ptr<void>(this->io_alive_),
                                      socket_keeper = socket_keeper_](const std::error_code& ec, std::size_t length) mutable {
      (void)socket_keeper;
      if (alive.expired()) return;
      if (!ec) {
        auto callback = detail::hold_callback(on_data);
        if (callback) callback(std::string(read_msg->body.data(), length));
        if (!alive.expired()) do_read_data(std::move(self), std::move(read_msg));
      } else {
        do_close();
      }
    });
  }

  bool do_write(std::string msg, bool from_queue) {
    if (!is_open()) return false;
    if (msg.empty()) return !config_.auto_pack;

    if (config_.auto_pack && msg.size() > config_.max_body_size) {
      ASIO_NET_LOGE("write: body size=%zu > max_body_size=%u", msg.size(), config_.max_body_size);
      do_close();
      return false;
    }

    if (msg.size() > config_.max_send_buffer_size) {
      ASIO_NET_LOGE("write: body size=%zu > max_send_buffer_size=%u", msg.size(), config_.max_send_buffer_size);
      do_close();
      return false;
    }

    auto alive = std::weak_ptr<void>(io_alive_);
    auto& context = static_cast<asio::io_context&>(socket_->get_executor().context());
    // Queued messages already count toward send_buffer_now_.
    while (!from_queue && send_buffer_now_ > config_.max_send_buffer_size - msg.size()) {
      if (context.stopped() || !context.run_one() || alive.expired() || !is_open()) return false;
    }

    // queue for asio::async_write
    if (!from_queue && send_buffer_now_ != 0) {
      ASIO_NET_LOGV("queue for asio::async_write");
      send_buffer_now_ += msg.size();
      write_msg_queue_.emplace_back(std::move(msg));
      return true;
    }
    if (!from_queue) {
      send_buffer_now_ += msg.size();
    }

    auto keeper = std::make_unique<detail::message>(std::move(msg));
    std::array<asio::const_buffer, 2> buffer{};
    if (config_.auto_pack) {
      buffer[0] = asio::buffer(&keeper->length, sizeof(keeper->length));
      buffer[1] = asio::buffer(keeper->body);
    } else {
      buffer[0] = asio::buffer(keeper->body);
    }
    asio::async_write(*socket_, buffer,
                      [this, keeper = std::move(keeper), alive, socket_keeper = socket_keeper_](const std::error_code& ec, std::size_t /*length*/) {
                        (void)socket_keeper;
                        if (alive.expired()) return;
                        if (send_buffer_now_ >= keeper->body.size()) {
                          send_buffer_now_ -= keeper->body.size();
                        } else {
                          send_buffer_now_ = 0;
                        }
                        if (ec) {
                          do_close();
                          return;
                        }

                        if (!write_msg_queue_.empty()) {
                          asio::post(socket_->get_executor(), [this, msg = std::move(write_msg_queue_.front()), alive]() mutable {
                            if (alive.expired()) return;
                            do_write(std::move(msg), true);
                          });
                          write_msg_queue_.pop_front();
                        }
                      });
    return true;
  }

  void do_close() {
    io_alive_ = std::make_shared<uint8_t>();
    reset_data();

    if (!is_open()) return;
    asio::error_code ec;
    get_socket().close(ec);
    if (ec) {
      ASIO_NET_LOGE("do_close: %s", ec.message().c_str());
    }
    auto callback = detail::hold_callback(on_close);
    if (callback) callback();
  }

  void reset_data() {
    send_buffer_now_ = 0;
    write_msg_queue_.clear();
    write_msg_queue_.shrink_to_fit();
  }

 public:
  std::function<void()> on_close;
  std::function<void(std::string)> on_data;

 protected:
  std::shared_ptr<void> is_alive_ = std::make_shared<uint8_t>();

 private:
  typename socket_impl<T>::socket* socket_ = nullptr;
  std::shared_ptr<void> socket_keeper_;
  tcp_config config_;
  std::shared_ptr<void> io_alive_ = std::make_shared<uint8_t>();
  size_t send_buffer_now_ = 0;
  std::deque<std::string> write_msg_queue_;
};

}  // namespace detail
}  // namespace asio_net
