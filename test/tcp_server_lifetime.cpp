#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "asio_net/dds_client.hpp"
#include "asio_net/dds_server.hpp"
#include "asio_net/rpc_client.hpp"
#include "asio_net/rpc_server.hpp"
#include "asio_net/tcp_client.hpp"
#include "asio_net/tcp_server.hpp"
#include "assert_def.h"

template <typename Server, typename Protocol>
void check_destroy_in_callback(asio::io_context& context, std::unique_ptr<Server> server,
                               const typename Protocol::endpoint& endpoint) {
  int calls = 0;
  server->on_session = [&, seen = 0](auto weak) mutable {
    auto session = weak.lock();
    ASSERT(session);
    session->close();
    if (++seen == 2) server.reset();
    calls = seen;  // The callable must survive destroying its owner.
  };
  server->start();
  for (int expected = 1; expected <= 2; ++expected) {
    typename Protocol::socket peer(context);
    bool connected = false;
    peer.async_connect(endpoint, [&](const std::error_code& ec) {
      ASSERT(!ec);
      connected = true;
    });
    context.restart();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((!connected || calls < expected) && std::chrono::steady_clock::now() < deadline) {
      if (context.run_one_until(deadline) == 0) break;
    }
    ASSERT(calls == expected);
    ASSERT(connected);
  }
  ASSERT(!server);
  // Drain cancelled operations too, so callbacks queued before destruction run.
  context.restart();
  context.run_for(std::chrono::seconds(5));
  ASSERT(context.stopped());
}

// Destroy a client with a raw, frame-header, or frame-body read still pending.
// MSVC Debug checks that Asio's receive buffer survives cancellation completion.
void check_destroy_client(bool auto_pack, bool partial_frame) {
  asio::io_context context;
  asio::ip::tcp::acceptor acceptor(context, {asio::ip::tcp::v4(), 0});
  asio::ip::tcp::socket peer(context);
  bool accepted = false;
  acceptor.async_accept(peer, [&](const std::error_code& ec) {
    ASSERT(!ec);
    accepted = true;
  });
  asio_net::tcp_config config;
  config.auto_pack = auto_pack;
  auto client = std::make_unique<asio_net::tcp_client>(context, config);
  bool opened = false;
  client->on_open = [&] { opened = true; };
  client->on_open_failed = [](const std::error_code& ec) { ASSERT(!ec); };
  client->open("127.0.0.1", acceptor.local_endpoint().port());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((!opened || !accepted) && std::chrono::steady_clock::now() < deadline) {
    if (context.run_one_until(deadline) == 0) break;
  }
  ASSERT(opened && accepted);
  if (partial_frame) {
    const uint32_t length = 1024;
    asio::write(peer, asio::buffer(&length, sizeof(length)));
    // Process the header and leave the body read pending.
    ASSERT(context.run_one_until(deadline) != 0);
  }
  client.reset();
  peer.close();
  context.restart();
  context.run_for(std::chrono::seconds(5));
  ASSERT(context.stopped());
}

void check_destroy_client_in_on_data(bool auto_pack) {
  asio::io_context context;
  asio::ip::tcp::acceptor acceptor(context, {asio::ip::address_v4::loopback(), 0});
  asio::ip::tcp::socket peer(context);
  bool accepted = false;
  acceptor.async_accept(peer, [&](const std::error_code& ec) {
    ASSERT(!ec);
    accepted = true;
    const std::string payload = "hello";
    if (auto_pack) {
      const uint32_t len = static_cast<uint32_t>(payload.size());
      asio::write(peer, asio::buffer(&len, sizeof(len)));
    }
    asio::write(peer, asio::buffer(payload));
  });
  asio_net::tcp_config config;
  config.auto_pack = auto_pack;
  auto client = std::make_unique<asio_net::tcp_client>(context, config);
  std::string got;
  client->on_data = [&](std::string data) {
    got = std::move(data);
    client.reset();
  };
  client->open("127.0.0.1", acceptor.local_endpoint().port());
  context.run_for(std::chrono::seconds(5));
  ASSERT(accepted);
  ASSERT(!client);
  ASSERT(got == "hello");
}

void check_session_outlives_server() {
  asio::io_context context;
  asio::ip::tcp::acceptor probe(context, {asio::ip::address_v4::loopback(), 0});
  const auto port = probe.local_endpoint().port();
  probe.close();
  asio_net::tcp_config config;
  config.auto_pack = true;
  auto server = std::make_unique<asio_net::tcp_server>(context, port, config);
  std::weak_ptr<asio_net::tcp_session> live_session;
  server->on_session = [&](std::weak_ptr<asio_net::tcp_session> ws) {
    live_session = ws;
    auto session = ws.lock();
    ASSERT(session);
    session->on_data = [ws](std::string data) {
      auto s = ws.lock();
      ASSERT(s);
      ASSERT(s->send(std::move(data)));
    };
    server.reset();
  };
  server->start();

  asio_net::tcp_client client(context, config);
  std::string echoed;
  client.on_open = [&] { ASSERT(client.send("ping")); };
  client.on_data = [&](std::string data) {
    echoed = std::move(data);
    client.close();
  };
  client.open("127.0.0.1", port);
  context.run_for(std::chrono::seconds(5));
  ASSERT(!server);
  ASSERT(echoed == "ping");
  ASSERT(live_session.expired());
}

void check_destroy_rpc_client_in_on_close() {
  asio::io_context context;
  asio::ip::tcp::acceptor probe(context, {asio::ip::address_v4::loopback(), 0});
  const auto port = probe.local_endpoint().port();
  probe.close();
  asio_net::rpc_server server(context, port);
  server.on_session = [](std::weak_ptr<asio_net::rpc_session> ws) {
    auto s = ws.lock();
    ASSERT(s);
    s->close();
  };
  server.start();

  auto client = std::make_unique<asio_net::rpc_client>(context);
  bool closed = false;
  client->on_close = [&] {
    closed = true;
    client.reset();
    context.stop();
  };
  client->open("127.0.0.1", port);
  context.run_for(std::chrono::seconds(5));
  ASSERT(closed);
  ASSERT(!client);
}

void check_dds_lifecycle_and_unsubscribe() {
  asio::io_context context;
  {
    asio_net::dds_client stopped_client(context);
    context.stop();
    stopped_client.wait_open();
    ASSERT(!stopped_client.is_open);
    context.restart();
  }

  asio::ip::tcp::acceptor probe(context, {asio::ip::address_v4::loopback(), 0});
  const auto port = probe.local_endpoint().port();
  probe.close();
  auto server = std::make_unique<asio_net::dds_server>(context, port);
  server->start(false);

  asio_net::dds_client sub(context);
  asio_net::dds_client pub(context);
  bool saw_open_true = false;
  bool saw_close_false = false;
  int received = 0;
  uintptr_t sub_id = 0;
  sub.on_open = [&] { saw_open_true = sub.is_open; };
  sub.on_close = [&] { saw_close_false = !sub.is_open; };
  sub_id = sub.subscribe("t", [&](const std::string& v) {
    ASSERT(v == "first");
    ++received;
    ASSERT(sub.unsubscribe(sub_id));
  });
  sub.open("127.0.0.1", port);
  sub.wait_open();
  ASSERT(saw_open_true);
  pub.open("127.0.0.1", port);
  pub.wait_open();

  // Publish once (subscriber self-unsubscribes), then publish again.
  pub.publish("t", std::string("first"));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (received < 1 && std::chrono::steady_clock::now() < deadline) {
    if (context.run_one_until(deadline) == 0) break;
  }
  ASSERT(received == 1);
  context.run_for(std::chrono::milliseconds(20));
  pub.publish("t", std::string("second"));
  context.run_for(std::chrono::milliseconds(20));
  ASSERT(received == 1);

  // Destroying dds_server before clients disconnect must not crash.
  server.reset();
  sub.close();
  pub.close();
  ASSERT(saw_close_false);
  // Drain server-side session EOF/on_close callbacks after server destruction.
  context.run_for(std::chrono::milliseconds(20));
}

void check_destroy_rpc_server_in_on_session() {
  asio::io_context context;
  asio::ip::tcp::acceptor probe(context, {asio::ip::address_v4::loopback(), 0});
  const auto port = probe.local_endpoint().port();
  probe.close();
  auto server = std::make_unique<asio_net::rpc_server>(context, port);
  int calls = 0;
  server->on_session = [&, seen = 0](std::weak_ptr<asio_net::rpc_session> ws) mutable {
    auto s = ws.lock();
    ASSERT(s);
    s->close();
    server.reset();
    calls = ++seen;  // The callable must survive destroying its owner.
  };
  server->start();

  asio_net::rpc_client client(context);
  client.on_close = [&] { context.stop(); };
  client.open("127.0.0.1", port);
  context.run_for(std::chrono::seconds(5));
  ASSERT(!server);
  ASSERT(calls == 1);
}

#ifdef ASIO_NET_ENABLE_SSL
void check_ssl_client_reconnect() {
  asio::io_context context;
  asio::ssl::context server_ssl(asio::ssl::context::sslv23);
  server_ssl.set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::single_dh_use);
  server_ssl.set_password_callback([](std::size_t, asio::ssl::context_base::password_purpose) { return "test"; });
  server_ssl.use_certificate_chain_file(OPENSSL_PEM_PATH "server.pem");
  server_ssl.use_private_key_file(OPENSSL_PEM_PATH "server.pem", asio::ssl::context::pem);
  server_ssl.use_tmp_dh_file(OPENSSL_PEM_PATH "dh4096.pem");

  asio::ip::tcp::acceptor probe(context, {asio::ip::address_v4::loopback(), 0});
  const auto port = probe.local_endpoint().port();
  probe.close();

  asio_net::tcp_config config;
  config.auto_pack = true;
  asio_net::tcp_server_ssl server(context, port, server_ssl, config);
  server.on_session = [](std::weak_ptr<asio_net::tcp_session_ssl> ws) {
    auto session = ws.lock();
    ASSERT(session);
    session->on_data = [ws](std::string data) {
      auto s = ws.lock();
      ASSERT(s);
      ASSERT(s->send(std::move(data)));
    };
  };
  server.on_handshake_error = [](std::error_code ec) { ASSERT(!ec); };
  server.start();

  asio::ssl::context client_ssl(asio::ssl::context::sslv23);
  client_ssl.load_verify_file(OPENSSL_PEM_PATH "ca.pem");
  auto client = std::make_unique<asio_net::tcp_client_ssl>(context, client_ssl, config);
  int opens = 0;
  int echoed = 0;
  client->set_reconnect(1);
  client->on_open = [&] {
    ++opens;
    ASSERT(client->send(opens == 1 ? "first" : "second"));
  };
  client->on_open_failed = [](std::error_code ec) { ASSERT(!ec); };
  client->on_data = [&](std::string data) {
    ++echoed;
    if (echoed == 1) {
      ASSERT(data == "first");
      client->close(true);
    } else {
      ASSERT(data == "second");
      client.reset();
      context.stop();
    }
  };
  client->open("127.0.0.1", port);
  context.run_for(std::chrono::seconds(5));
  ASSERT(opens == 2);
  ASSERT(echoed == 2);
  ASSERT(!client);
}
#endif

int main() {
  check_destroy_client(false, false);
  check_destroy_client(true, false);
  check_destroy_client(true, true);
  check_destroy_client_in_on_data(false);
  check_destroy_client_in_on_data(true);
  check_session_outlives_server();
  check_destroy_rpc_client_in_on_close();
  check_destroy_rpc_server_in_on_session();
  check_dds_lifecycle_and_unsubscribe();
#ifdef ASIO_NET_ENABLE_SSL
  check_ssl_client_reconnect();
#endif
  {
    asio::io_context context;
    auto client = std::make_unique<asio_net::tcp_client>(context);
    client->set_reconnect(10000);
    client->check_reconnect();
    client.reset();
    context.run_for(std::chrono::seconds(5));
    ASSERT(context.stopped());
  }
  for (bool auto_pack : {false, true}) {
    asio::io_context context;
    asio::ip::tcp::acceptor probe(context, {asio::ip::tcp::v4(), 0});
    auto port = probe.local_endpoint().port();
    probe.close();
    asio_net::tcp_config config;
    config.auto_pack = auto_pack;
    auto server = std::make_unique<asio_net::tcp_server>(context, port, config);
    check_destroy_in_callback<asio_net::tcp_server, asio::ip::tcp>(
        context, std::move(server), {asio::ip::address_v4::loopback(), port});
  }
// Match the domain socket tests in CI: Asio also defines this feature macro on
// Windows, where it does not guarantee that binding a Unix socket is supported.
#if defined(ASIO_HAS_LOCAL_SOCKETS) && !defined(_WIN32)
  {
    asio::io_context context;
    auto endpoint = std::string("asio-net-lifetime-") +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".sock";
    auto server = std::make_unique<asio_net::domain_tcp_server>(context, endpoint);
    check_destroy_in_callback<asio_net::domain_tcp_server, asio::local::stream_protocol>(context, std::move(server),
                                                                                       asio::local::stream_protocol::endpoint(endpoint));
    ASSERT(std::remove(endpoint.c_str()) == 0);
  }
#endif
}
