#include "asio_net.hpp"

#ifdef ASIO_NET_ENABLE_SSL
void check_ssl_endpoints(asio_net::tcp_client_ssl& client) {
  client.local_endpoint();
  client.remote_endpoint();
}
#endif
