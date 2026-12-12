#pragma once

#include <utility>
#include <vector>

#include "asio.hpp"

#include "dds_inner_cmd.hpp"
#include "dds_type.hpp"
#include "rpc_server_t.hpp"

namespace asio_net {
namespace detail {

template <detail::socket_type T>
class dds_server_t {
 public:
  dds_server_t(asio::io_context& io_context, uint16_t port) : server_(io_context, port) {
    static_assert(T == detail::socket_type::normal, "");
    init();
  }

#ifdef ASIO_NET_ENABLE_SSL
  dds_server_t(asio::io_context& io_context, uint16_t port, asio::ssl::context& ssl_context) : server_(io_context, port, ssl_context) {
    static_assert(T == detail::socket_type::ssl, "");
    init();
  }
#endif

  dds_server_t(asio::io_context& io_context, const std::string& endpoint) : server_(io_context, endpoint) {
    static_assert(T == detail::socket_type::domain, "");
    init();
  }

  void start(bool loop) {
    server_.start(loop);
  }

 private:
  void init() {
    auto alive = std::weak_ptr<void>(is_alive_);
    server_.on_session = [this, alive](const std::weak_ptr<detail::rpc_session_t<T>>& rs) {
      if (alive.expired()) return;
      ASIO_NET_LOGD("dds_server_t<%d>: on_session", (int)T);
      auto session = rs.lock();
      if (!session) return;
      auto rpc = session->rpc;
      session->on_close = [this, alive, rpc_wp = dds::rpc_w(rpc)] {
        if (alive.expired()) return;
        if (auto rpc_sp = rpc_wp.lock()) {
          remove_rpc(rpc_sp);
        }
      };

      rpc->subscribe(cmd_update_topic_list, [this, alive, rpc_wp = dds::rpc_w(rpc)](const std::vector<std::string>& topic_list) {
        if (alive.expired()) return;
        update_topic_list(rpc_wp.lock(), topic_list);
      });
      rpc->subscribe(cmd_publish, [this, alive, rpc_wp = dds::rpc_w(rpc)](const dds::Msg& msg) {
        if (alive.expired()) return;
        publish(msg, rpc_wp);
      });
    };
  }

  void publish(const dds::Msg& msg, const dds::rpc_w& from_rpc) {
    auto it = topic_rpc_map_.find(msg.topic);
    if (it != topic_rpc_map_.cend()) {
      auto from_rpc_sp = from_rpc.lock();
      auto subscribers = it->second;
      for (const auto& rpc : subscribers) {
        if (rpc == from_rpc_sp) continue;
        rpc->cmd(cmd_publish)->msg(msg)->retry(-1)->call();
      }
    }
  }

  void remove_rpc(const dds::rpc_s& rpc) {
    std::vector<std::string> empty_topic;
    for (auto& kv : topic_rpc_map_) {
      const auto& topic = kv.first;
      auto& rpc_set = kv.second;
      auto it = rpc_set.find(rpc);
      if (it != rpc_set.cend()) {
        rpc_set.erase(it);
        if (rpc_set.empty()) {
          empty_topic.push_back(topic);
        }
      }
    }
    for (const auto& item : empty_topic) {
      topic_rpc_map_.erase(item);
    }
  }

  void update_topic_list(const dds::rpc_s& rpc, const std::vector<std::string>& topic_list) {
    if (!rpc) return;
    remove_rpc(rpc);
    for (const auto& topic : topic_list) {
      topic_rpc_map_[topic].insert(rpc);
    }
  }

 private:
  detail::rpc_server_t<T> server_;
  std::unordered_map<std::string, std::set<dds::rpc_s>> topic_rpc_map_;
  std::shared_ptr<void> is_alive_ = std::make_shared<uint8_t>();
};

}  // namespace detail
}  // namespace asio_net
