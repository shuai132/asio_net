#pragma once

#include <deque>
#include <memory>
#include <utility>

#include "asio.hpp"
#include "asio_net/detail/log.h"
#include "asio_net/detail/message.hpp"
#include "config.hpp"
#include "detail/callback.hpp"
#include "detail/noncopyable.hpp"

namespace asio_net {

class serial_port : detail::noncopyable {
 public:
  explicit serial_port(asio::io_context& io_context, serial_config config = {})
      : io_context_(io_context), serial_(io_context), config_(std::move(config)) {}

  ~serial_port() {
    is_alive_.reset();
    asio::error_code ec;
    if (reconnect_timer_) reconnect_timer_->cancel();
    serial_.cancel(ec);
    serial_.close(ec);
  }

  template <typename Option>
  inline void set_option(const Option& option) {
    serial_.set_option(option);
  }

  template <typename Option>
  inline void get_option(Option& option) {
    serial_.get_option(option);
  }

  void open(std::string device = {}) {
    if (!device.empty()) {
      config_.device = std::move(device);
    }
    try_open();
  }

  bool is_open() const {
    return serial_.is_open();
  }

  void send(std::string msg) {
    do_write(std::move(msg), false);
  }

  void close() {
    cancel_reconnect();
    do_close();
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

  serial_config& config() {
    return config_;
  }

  void run() {
    auto work = asio::make_work_guard(io_context_);
    io_context_.run();
  }

 private:
  void try_open() {
    auto alive = std::weak_ptr<void>(is_alive_);
    {
      auto callback = detail::hold_callback(on_try_open);
      if (callback) callback();
    }
    if (alive.expired()) return;
    bool opened = false;
    try {
      serial_.open(config_.device);
      opened = true;
      {
        auto callback = detail::hold_callback(on_open);
        if (callback) callback();
      }
      if (alive.expired()) return;
      do_read_data(std::make_unique<std::string>(config_.max_recv_buffer_size, '\0'));
    } catch (const std::system_error& e) {
      if (opened && serial_.is_open()) {
        asio::error_code ec;
        serial_.close(ec);
      }
      auto callback = detail::hold_callback(on_open_failed);
      if (callback) callback(e.code());
      if (!alive.expired()) check_reconnect();
    }
  }

  void do_write(std::string msg, bool from_queue) {
    if (!is_open() || msg.empty()) return;
    auto alive = std::weak_ptr<void>(is_alive_);
    for (;;) {
      // run_one() may dispatch a callback that changes the limit.
      const auto limit = config_.max_send_buffer_size;
      if (msg.size() > limit) {
        ASIO_NET_LOGE("msg size=%zu > max_send_buffer_size=%u", msg.size(), limit);
        do_close();
        return;
      }
      if (from_queue || send_buffer_now_ <= limit - msg.size()) break;
      ASIO_NET_LOGV("block wait send_buffer idle");
      if (io_context_.stopped() || !io_context_.run_one() || alive.expired() || !is_open()) return;
    }

    // queue for asio::async_write
    if (!from_queue && send_buffer_now_ != 0) {
      ASIO_NET_LOGV("queue for asio::async_write");
      send_buffer_now_ += (uint32_t)msg.size();
      write_msg_queue_.emplace_back(std::move(msg));
      return;
    }
    if (!from_queue) {
      send_buffer_now_ += (uint32_t)msg.size();
    }

    auto keeper = std::make_unique<detail::message>(std::move(msg));
    auto buffer = asio::buffer(keeper->body);
    asio::async_write(serial_, buffer, [this, keeper = std::move(keeper), alive](const std::error_code& ec, std::size_t /*length*/) {
      if (alive.expired()) return;
      send_buffer_now_ -= (uint32_t)keeper->body.size();
      if (ec) {
        do_close();
        return;
      }

      if (!write_msg_queue_.empty()) {
        asio::post(io_context_, [this, msg = std::move(write_msg_queue_.front()), alive]() mutable {
          if (alive.expired()) return;
          do_write(std::move(msg), true);
        });
        write_msg_queue_.pop_front();
      }
    });
  }

  void do_close() {
    // Invalidate pending operations before a callback can reopen the port.
    is_alive_ = std::make_shared<uint8_t>();
    reset_data();
    check_reconnect();

    if (!is_open()) return;
    asio::error_code ec;
    serial_.close(ec);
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

  void do_read_data(std::unique_ptr<std::string> data) {
    auto buffer = asio::buffer(*data);
    auto alive = std::weak_ptr<void>(is_alive_);
    serial_.async_read_some(buffer, [this, alive, data = std::move(data)](const std::error_code& ec, std::size_t length) mutable {
      if (alive.expired()) return;
      if (!ec) {
        auto callback = detail::hold_callback(on_data);
        if (callback) callback(std::string(data->data(), length));
        if (!alive.expired()) do_read_data(std::move(data));
      } else {
        do_close();
      }
    });
  }

  void check_reconnect() {
    if (reconnect_timer_) {
      reconnect_timer_->expires_after(std::chrono::milliseconds(reconnect_ms_));
      auto alive = std::weak_ptr<void>(is_alive_);
      reconnect_timer_->async_wait([this, alive](std::error_code ec) {
        if (alive.expired()) return;
        if (!ec && !is_open()) {
          try_open();
        }
      });
    }
  }

 public:
  std::function<void()> on_try_open;
  std::function<void()> on_open;
  std::function<void(std::error_code)> on_open_failed;
  std::function<void()> on_close;

  std::function<void(std::string)> on_data;

 private:
  asio::io_context& io_context_;
  asio::serial_port serial_;
  serial_config config_;

  uint32_t send_buffer_now_ = 0;
  std::deque<std::string> write_msg_queue_;

  std::unique_ptr<asio::steady_timer> reconnect_timer_;
  uint32_t reconnect_ms_ = 0;
  std::shared_ptr<void> is_alive_ = std::make_shared<uint8_t>();
};

}  // namespace asio_net
