#include <cstdlib>
#include <fcntl.h>

#include "asio_net/serial_port.hpp"
#include "assert_def.h"

int main() {
  asio::io_context context;
  asio::posix::stream_descriptor peer(context, posix_openpt(O_RDWR | O_NOCTTY));
  const int fd = peer.native_handle();
  ASSERT(grantpt(fd) == 0 && unlockpt(fd) == 0);
  auto device = ptsname(fd);
  ASSERT(device);
  asio_net::serial_port port(context, {device, 10});
  port.open();
  ASSERT(port.is_open());
  // Re-calling open() on an already-open port must not close the active connection.
  port.open();
  ASSERT(port.is_open());

  port.close();
  port.open();
  context.poll();  // Drain the old read cancellation.
  ASSERT(port.is_open());

  std::string received(10, '\0');
  asio::async_read(peer, asio::buffer(received), [&](asio::error_code ec, std::size_t) {
    ASSERT(!ec && received == "abcdefghij");
    port.send("12345678901");
    ASSERT(!port.is_open());
  });
  asio::post(context, [&] {
    port.send("");
    port.send("abcd");
    port.send("efghij");
  });
  context.run();
  ASSERT(received == "abcdefghij");

  context.restart();
  port.config().max_send_buffer_size = 10;
  int open_attempts = 0;
  port.set_reconnect(1);
  port.on_open = [&] {
    if (++open_attempts == 1) {
      throw std::system_error(std::make_error_code(std::errc::invalid_argument));
    }
    port.close();
  };
  port.open();
  context.run_for(std::chrono::seconds(2));
  ASSERT(open_attempts == 2);
  port.on_open = nullptr;

  context.restart();
  port.open();
  ASSERT(port.is_open());
  asio::post(context, [&] {
    // The second send runs this handler while waiting for capacity.
    asio::post(context, [&] { port.config().max_send_buffer_size = 4; });
    port.send("123456");
    port.send("abcdef");
    ASSERT(!port.is_open());
  });
  context.run();

  // Destroying serial_port inside on_data must keep the running callback alive.
  context.restart();
  auto owned = std::make_unique<asio_net::serial_port>(context, asio_net::serial_config{device, 10});
  int callbacks = 0;
  owned->on_data = [&, seen = 0](const std::string& data) mutable {
    ASSERT(!data.empty());
    owned.reset();
    callbacks = ++seen;
  };
  owned->open();
  ASSERT(owned->is_open());
  const std::string ping = "hi";
  asio::write(peer, asio::buffer(ping));
  context.run_for(std::chrono::seconds(2));
  ASSERT(!owned);
  ASSERT(callbacks == 1);
}
