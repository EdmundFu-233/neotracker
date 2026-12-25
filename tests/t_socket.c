/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

/* System */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* Opentracker */
#include "ot_ip.h"
#include "ot_socket.h"
#include "trackerlogic.h"
#include "test.h"

/* These cases talk to the loopback interface rather than to a mock, because
   what is worth pinning down here is the behaviour of the socket options the
   rest of the tracker relies on, and only the kernel can report that. */

static const char ip_any[16] = {0};
static const char ip_loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
static const char ip_v4_loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1};
/* RFC 3849 reserves 2001:db8::/32 for documentation, so no host carries it */
static const char ip_unassigned[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

/* What a socket ended up bound to, which is not always what was asked for: a
   FreeBSD jail, for one, rewrites a loopback bind to the address it was given.
   A datagram a socket sends to itself must come back carrying this, so the
   cases below compare against it rather than against the address they passed
   to the bind. */
static void bound_address(int s, char ip[16], uint16_t *port) {
  struct sockaddr_storage ss;
  socklen_t               len = sizeof(ss);

  memset(&ss, 0, sizeof(ss));
  memset(ip, 0, 16);
  *port = 0;
  if (getsockname(s, (struct sockaddr *)&ss, &len) == -1)
    return;

  /* Spelled out here rather than borrowed from ot_socket.c, so that a wrong
     idea about how a kernel reports an address cannot hide in both at once */
  if (ss.ss_family == AF_INET) {
    const struct sockaddr_in *sa = (const struct sockaddr_in *)&ss;

    memcpy(ip, ip_v4mapped_prefix, sizeof(ip_v4mapped_prefix));
    memcpy(ip + sizeof(ip_v4mapped_prefix), &sa->sin_addr, 4);
    *port = ntohs(sa->sin_port);
  } else {
    const struct sockaddr_in6 *sa = (const struct sockaddr_in6 *)&ss;

    memcpy(ip, &sa->sin6_addr, 16);
    *port = ntohs(sa->sin6_port);
  }
}

static int is_nonblocking(int s) {
  int flags = fcntl(s, F_GETFL, 0);
  return flags != -1 && (flags & O_NONBLOCK) != 0;
}

static int sock_flag(int s, int level, int option) {
  int       value = -1;
  socklen_t len   = sizeof(value);

  if (getsockopt(s, level, option, &value, &len) == -1)
    return -1;
  return value != 0;
}

/* Wait for one event, so a test never blocks forever on a lost packet */
static int wait_for_ms(int s, short events, int timeout_ms) {
  struct pollfd pfd;

  pfd.fd      = s;
  pfd.events  = events;
  pfd.revents = 0;
  return poll(&pfd, 1, timeout_ms) == 1;
}

static int wait_for(int s, short events) { return wait_for_ms(s, events, 2000); }

/* ------------------------------------------------------------ invariants */

/* Asked for the wildcard address, because a socket bound to one specific
   IPv6 address cannot carry IPv4 traffic anyway and Linux turns IPV6_V6ONLY
   back on in that case. The tracker's own default is the wildcard. */
static void case_socket_options(void) {
  int udp, tcp;

  test_case("a bound udp socket is non blocking and serves both families");
  udp = socket_udp_bind(ip_any, 0, SOCKET_EXCLUSIVE);
  CHECK(udp != -1);
  CHECK_INT(is_nonblocking(udp), 1);
  CHECK_INT(sock_flag(udp, IPPROTO_IPV6, IPV6_V6ONLY), 0);
  close(udp);

  test_case("a listening tcp socket is non blocking and serves both families");
  tcp = socket_tcp_listen(ip_any, 0, SOCKET_EXCLUSIVE);
  CHECK(tcp != -1);
  CHECK_INT(is_nonblocking(tcp), 1);
  CHECK_INT(sock_flag(tcp, IPPROTO_IPV6, IPV6_V6ONLY), 0);
  close(tcp);
}

#ifdef SO_REUSEPORT
static void case_sharing_is_opt_in(void) {
  int s;

  test_case("an address is exclusive unless sharing is asked for");
  s = socket_udp_bind(ip_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(s != -1);
  CHECK_INT(sock_flag(s, SOL_SOCKET, SO_REUSEPORT), 0);
  close(s);

  test_case("and shared when it is");
  s = socket_udp_bind(ip_loopback, 0, SOCKET_SHARED);
  CHECK(s != -1);
  CHECK_INT(sock_flag(s, SOL_SOCKET, SO_REUSEPORT), 1);
  close(s);
}
#endif

/* ------------------------------------------------------------------- udp */

static void case_udp_buffers_are_enlarged(void) {
  int       plain = socket(AF_INET6, SOCK_DGRAM, 0), s = socket_udp_bind(ip_loopback, 0, SOCKET_EXCLUSIVE);
  int       before = 0, after = 0;
  socklen_t len = sizeof(int);

  test_case("a udp socket has at least the receive buffer it would have had anyway");
  CHECK_INT(getsockopt(plain, SOL_SOCKET, SO_RCVBUF, &before, &len), 0);
  CHECK_INT(getsockopt(s, SOL_SOCKET, SO_RCVBUF, &after, &len), 0);
  CHECK(after >= before);
  close(plain);
  close(s);
}

static void case_udp_roundtrip(void) {
  char     buf[32], ip[16], own_ip[16];
  uint16_t port = 0, own_port = 0;
  int      s;

  test_case("a datagram comes back with the sender's address and port");
  s = socket_udp_bind(ip_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(s != -1);
  bound_address(s, own_ip, &own_port);
  CHECK(own_port != 0);
  CHECK_INT(socket_send(s, "opentracker", 11, own_ip, own_port), 11);
  CHECK_INT(wait_for(s, POLLIN), 1);
  CHECK_INT(socket_recv(s, buf, sizeof(buf), ip, &port), 11);
  CHECK_MEM(buf, "opentracker", 11);
  CHECK_MEM(ip, own_ip, 16);
  CHECK_INT(port, own_port);
  close(s);
}

/* udp_workers_deinit and livesync_deinit end a read another thread is parked
   in by signalling that thread. Which mechanisms wake a blocked reader
   differs between kernels -- shutting the socket down does so on Linux and
   FreeBSD but not on Darwin, closing it does so on Darwin but not on Linux --
   so the one the tracker relies on is checked rather than assumed. The
   watchdog is the test's own: where a reader is not woken this fails with a
   figure to look at instead of hanging the suite. */
static _Atomic int reader_returned;
static int         reader_socket;

static void        reader_wake(int s) { (void)s; }

static void       *blocked_reader(void *args) {
  char     buf[32], ip[16];
  uint16_t port = 0;

  (void)args;
  socket_recv(reader_socket, buf, sizeof(buf), ip, &port);
  atomic_store(&reader_returned, 1);
  return NULL;
}

static void case_a_signal_ends_a_blocking_read(void) {
  struct sigaction sa;
  struct timeval   watchdog = {2, 0};
  pthread_t        thread;
  int              waited;

  test_case("a signal ends a read another thread is parked in");
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = reader_wake;
  sa.sa_flags   = 0; /* SA_RESTART would resume the read instead of ending it */
  CHECK_INT(sigaction(OT_SIGNAL_WAKE, &sa, NULL), 0);

  atomic_store(&reader_returned, 0);
  reader_socket = socket_udp_bind(ip_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(reader_socket != -1);
  CHECK_INT(socket_set_blocking(reader_socket, 1), 0);
  CHECK_INT(setsockopt(reader_socket, SOL_SOCKET, SO_RCVTIMEO, &watchdog, sizeof(watchdog)), 0);

  CHECK_INT(pthread_create(&thread, NULL, blocked_reader, NULL), 0);
  usleep(100000); /* long enough to be sure it reached the read */
  CHECK_INT(pthread_kill(thread, OT_SIGNAL_WAKE), 0);

  for (waited = 0; waited < 1000 && !atomic_load(&reader_returned); ++waited)
    usleep(1000);
  CHECK(waited < 1000);
  pthread_join(thread, NULL);
  close(reader_socket);
}

/* What a deferred accept is for is a descriptor that already has the request
   in it, so what is checked is the silence before: a client that has
   connected but said nothing must not make the listener readable. Kernels
   that cannot do this say so, and then there is nothing to check. */
static void case_deferred_accept(void) {
  struct sockaddr_in6 address;
  char                ip[16];
  uint16_t            port = 0;
  int                 listener, client;

  test_case("a connection that has sent nothing is held back from accept");
  listener = socket_tcp_listen(ip_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(listener != -1);
  if (socket_defer_accept(listener) == -1) {
    close(listener);
    return;
  }
  bound_address(listener, ip, &port);

  client = socket(AF_INET6, SOCK_STREAM, 0);
  CHECK(client != -1);
  memset(&address, 0, sizeof(address));
  address.sin6_family = AF_INET6;
  address.sin6_port   = htons(port);
  memcpy(&address.sin6_addr, ip_loopback, 16);
  CHECK_INT(connect(client, (struct sockaddr *)&address, sizeof(address)), 0);

  CHECK_INT(wait_for_ms(listener, POLLIN, 300), 0);

  CHECK_INT((int)write(client, "GET / HTTP/1.0\r\n\r\n", 18), 18);
  CHECK_INT(wait_for(listener, POLLIN), 1);

  close(client);
  close(listener);
}

/* An IPv4 peer must arrive in the v4 mapped form opentracker stores, however
   the kernel chose to report it. Linux fills a v4 mapped sockaddr_in6 here
   and the BSDs fill a plain sockaddr_in, so this is the case that tells the
   two apart. */
static void case_udp_v4mapped(void) {
  char     buf[32], ip[16], receiver_ip[16], sender_ip[16];
  uint16_t port = 0, receiver_port = 0, sender_port = 0;
  int      receiver, sender;

  test_case("an IPv4 sender is reported in its v4 mapped form");
  receiver = socket_udp_bind(ip_v4_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(receiver != -1);
  sender = socket_udp_bind(ip_v4_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(sender != -1);
  bound_address(receiver, receiver_ip, &receiver_port);
  bound_address(sender, sender_ip, &sender_port);
  CHECK_INT(ip_is_v4mapped(sender_ip), 1);

  CHECK_INT(socket_send(sender, "v4", 2, receiver_ip, receiver_port), 2);
  CHECK_INT(wait_for(receiver, POLLIN), 1);
  CHECK_INT(socket_recv(receiver, buf, sizeof(buf), ip, &port), 2);
  CHECK_INT(ip_is_v4mapped(ip), 1);
  CHECK_MEM(ip, sender_ip, 16);
  CHECK_INT(port, sender_port);
  close(sender);
  close(receiver);
}

/* ------------------------------------------------------------------- tcp */

static void case_tcp_roundtrip(void) {
  char     ip[16], listener_ip[16], client_ip[16];
  uint16_t port = 0, listener_port = 0, client_port = 0;
  int      listener, client, accepted;

  test_case("a connection is accepted and carries the caller's address");
  listener = socket_tcp_listen(ip_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(listener != -1);
  bound_address(listener, listener_ip, &listener_port);
  CHECK(listener_port != 0);

  client = socket_tcp_connect(ip_loopback, 0, listener_ip, listener_port);
  CHECK(client != -1);
  CHECK_INT(wait_for(client, POLLOUT), 1);
  CHECK_INT(socket_is_connected(client), 1);
  bound_address(client, client_ip, &client_port);

  CHECK_INT(wait_for(listener, POLLIN), 1);
  accepted = socket_accept(listener, ip, &port);
  CHECK(accepted != -1);
  CHECK_MEM(ip, client_ip, 16);
  CHECK_INT(port, client_port);

  test_case("the accepted socket is handed over non blocking");
  CHECK_INT(is_nonblocking(accepted), 1);

  close(accepted);
  close(client);
  close(listener);
}

static void case_connect_refused(void) {
  char     listener_ip[16];
  int      listener, client;
  uint16_t port;

  test_case("a refused connection is reported by socket_is_connected");
  /* Take a port, then drop it, so nothing is listening on it any more */
  listener = socket_tcp_listen(ip_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(listener != -1);
  bound_address(listener, listener_ip, &port);
  close(listener);

  client = socket_tcp_connect(ip_loopback, 0, listener_ip, port);
  CHECK(client != -1);
  CHECK_INT(wait_for(client, POLLOUT), 1);
  CHECK_INT(socket_is_connected(client), 0);
  CHECK_INT(errno, ECONNREFUSED);
  close(client);
}

/* --------------------------------------------------------- failed binds */

/* The lowest free descriptor is handed out first, so a number that stays put
   across a failing call shows the call did not keep a socket behind. */
static int next_descriptor(void) {
  int fd = dup(0);

  if (fd != -1)
    close(fd);
  return fd;
}

static void case_bind_failure(void) {
  int before;

  test_case("binding an address no interface carries fails");
  before = next_descriptor();
  CHECK(before != -1);
  CHECK_INT(socket_tcp_listen(ip_unassigned, 0, SOCKET_EXCLUSIVE), -1);
  CHECK_INT(socket_udp_bind(ip_unassigned, 0, SOCKET_EXCLUSIVE), -1);

  test_case("a failed bind leaves no socket behind");
  CHECK_INT(next_descriptor(), before);
}

/* The holder binds the way the tracker does, which lets a second socket in
   beside it, and that is what the probe is there to see through. */
static void case_a_taken_udp_address_is_noticed(void) {
  char     ip[16];
  uint16_t port;
  int      holder;

  test_case("a udp address somebody holds is reported as taken");
  holder = socket_udp_bind(ip_loopback, 0, SOCKET_SHARED);
  CHECK(holder != -1);
  bound_address(holder, ip, &port);
  CHECK_INT(socket_udp_is_taken(ip_loopback, port), 1);

  test_case("and as free again once it is let go");
  close(holder);
  CHECK_INT(socket_udp_is_taken(ip_loopback, port), 0);
}

#ifdef WANT_SYNC_LIVE
/* Reading an IPv4 multicast option back: Linux answers with an int, the BSDs
   with a single byte, so ask how much was written. */
static int mcast_option(int s, int option) {
  int       value = 0;
  socklen_t len   = sizeof(value);

  if (getsockopt(s, IPPROTO_IP, option, &value, &len) == -1)
    return -1;
  if (len == 1)
    return *(unsigned char *)&value;
  return value;
}

static void case_mcast_sender(void) {
  int s;

  test_case("the sending socket keeps its traffic on the local network");
  s = socket_mcast_bind(ip_v4_loopback, 0, 0);
  CHECK(s != -1);
  CHECK_INT(mcast_option(s, IP_MULTICAST_TTL), 1);

  test_case("and does not hear itself unless it is asked to");
  CHECK_INT(mcast_option(s, IP_MULTICAST_LOOP), 0);

  test_case("whoever sends from it is serving clients too, so it cannot block");
  CHECK_INT(is_nonblocking(s), 1);
  close(s);

  test_case("the proxy asks to hear itself and gets it");
  s = socket_mcast_bind(ip_v4_loopback, 0, 1);
  CHECK(s != -1);
  CHECK_INT(mcast_option(s, IP_MULTICAST_LOOP), 1);
  close(s);
}
#endif

/* More datagrams than fit one batch, each answered with something of its own */
static void case_batches_answer_whom_they_heard_from(void) {
  ot_socket_batch *batch = socket_batch_new();
  int              server, client[3], sent = 40, answered = 0, rounds = 0, i;
  char             ip[16];
  uint16_t         port;

  test_case("a batch answers every datagram to where it came from");
  CHECK(batch != NULL);
  server = socket_udp_bind(ip_v4_loopback, 0, SOCKET_EXCLUSIVE);
  CHECK(server != -1);
  bound_address(server, ip, &port);
  CHECK_INT(socket_batch_recv(server, batch), -1); /* non blocking and empty */

  for (i = 0; i < 3; ++i) {
    client[i] = socket_udp_bind(ip_v4_loopback, 0, SOCKET_EXCLUSIVE);
    CHECK(client[i] != -1);
  }
  for (i = 0; i < sent; ++i) {
    char number = (char)i;
    CHECK_INT(socket_send(client[i % 3], &number, 1, ip, port), 1);
  }

  while (answered < sent && ++rounds < 1000) {
    int received = socket_batch_recv(server, batch);

    CHECK(received <= OT_SOCKET_BATCH);
    for (i = 0; i < received; ++i) {
      ot_ip6 from;
      size_t len;
      char  *request = socket_batch_request(batch, i, &len, from), *reply;

      CHECK_INT(len, 1);
      CHECK_MEM(from, ip, 16);
      ++answered;
      /* Leave some out, so that replies and requests are numbered apart */
      if (*request % 4 == 3)
        continue;
      reply    = socket_batch_reply(batch);
      reply[0] = *request;
      reply[1] = 'r';
      socket_batch_queue(batch, i, 2);
    }
    CHECK_INT(socket_batch_send(server, batch), 0);
  }
  CHECK_INT(answered, sent);

  for (i = 0; i < sent; ++i) {
    ot_ip6   from;
    char     reply[8];
    uint16_t from_port;

    if (i % 4 == 3)
      continue;
    CHECK_INT(socket_recv(client[i % 3], reply, sizeof(reply), from, &from_port), 2);
    CHECK_INT(reply[0], i);
    CHECK_INT(reply[1], 'r');
    CHECK_INT(from_port, port);
  }

  for (i = 0; i < 3; ++i)
    close(client[i]);
  close(server);
  free(batch);
}

void test_socket(void) {
  case_socket_options();
#ifdef SO_REUSEPORT
  case_sharing_is_opt_in();
#endif
  case_udp_buffers_are_enlarged();
  case_udp_roundtrip();
  case_batches_answer_whom_they_heard_from();
  case_a_signal_ends_a_blocking_read();
  case_udp_v4mapped();
  case_tcp_roundtrip();
  case_deferred_accept();
  case_connect_refused();
  case_bind_failure();
  case_a_taken_udp_address_is_noticed();
#ifdef WANT_SYNC_LIVE
  case_mcast_sender();
#endif
}
