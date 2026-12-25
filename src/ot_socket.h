/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_SOCKET_H__
#define OT_SOCKET_H__

#include <stdint.h>
#include <sys/types.h>

#include "trackerlogic.h"

/* What the receive buffer of a udp socket is raised to. Linux doubles this for
   its own overhead, and then holds some 5000 announces. */
#define OT_UDP_RCVBUF    (2 * 1024 * 1024)

/* Every socket opentracker opens is an AF_INET6 socket with IPV6_V6ONLY
   cleared, so one descriptor serves both families and an IPv4 peer arrives
   as the v4 mapped address */

/* How an address may be shared with other sockets. Which socket option says
   so differs between kernels, which is socket_set_sharing's business.

   SHARED lets another socket bind the same address. BALANCED asks the kernel
   to spread arriving datagrams over the sockets that did, which is a
   different thing and not everywhere available: ask socket_can_balance
   before binding a group that depends on it. */
typedef enum { SOCKET_EXCLUSIVE, SOCKET_SHARED, SOCKET_BALANCED } socket_sharing;

/* Whether this kernel spreads datagrams over a group of sockets bound to one
   address. Where it does not, binding a group is worse than one socket with
   several readers, so the caller wants to know first. */
int     socket_can_balance(void);

/* Create, bind and, for TCP, listen. The returned socket is non blocking
   Returns -1 on failure with errno set */
int     socket_tcp_listen(const ot_ip6 ip, uint16_t port, socket_sharing sharing);
int     socket_udp_bind(const ot_ip6 ip, uint16_t port, socket_sharing sharing);

int     socket_udp_is_taken(const ot_ip6 ip, uint16_t port);

int     socket_tcp_connect(const ot_ip6 srcip, uint16_t srcport, const ot_ip6 dstip, uint16_t dstport);
int     socket_is_connected(int s);
int     socket_accept(int s, ot_ip6 ip, uint16_t *port);
int     socket_set_blocking(int s, int blocking);
int     socket_defer_accept(int s);

ssize_t socket_recv(int s, void *buf, size_t len, ot_ip6 ip, uint16_t *port);
ssize_t socket_send(int s, const void *buf, size_t len, const ot_ip6 ip, uint16_t port);

/* Datagrams received and answered with one system call each, where the kernel
   has recvmmsg and sendmmsg to offer. Everywhere else a batch holds a single
   datagram and costs what socket_recv and socket_send do.

   A request is cut off after OT_DATAGRAM_SIZE bytes, which is more than the
   longest scrape that is answered in full, and a reply has as much room. */
#ifdef __linux__
#define OT_SOCKET_BATCH  32
#else
#define OT_SOCKET_BATCH  1
#endif
#define OT_DATAGRAM_SIZE 2048

typedef struct ot_socket_batch ot_socket_batch;

/* Release it with free() */
ot_socket_batch *socket_batch_new(void);

/* A blocking socket waits for the first datagram only. Returns how many there
   were, or -1. */
int              socket_batch_recv(int s, ot_socket_batch *batch);
char            *socket_batch_request(ot_socket_batch *batch, int index, size_t *len, ot_ip6 ip);

/* Where the next reply goes. It is sent to where request number index came
   from once that has been queued. */
char            *socket_batch_reply(ot_socket_batch *batch);
void             socket_batch_queue(ot_socket_batch *batch, int index, size_t len);

/* Send all that is queued. Returns how many replies the kernel did not take. */
int              socket_batch_send(int s, ot_socket_batch *batch);

#ifdef WANT_SYNC_LIVE
/*
   socket_mcast_join takes the wildcard address and names the interface in the
   join, and hands back a blocking socket, since the thread that reads it does
   nothing else. socket_mcast_bind hands back a non blocking one, because the
   thread that sends from it is also serving clients. Incoming datagrams are
   read with socket_recv */
int     socket_mcast_join(const ot_ip6 group, const ot_ip6 interface, uint16_t port);
int     socket_mcast_bind(const ot_ip6 interface, uint16_t port, int loopback);
ssize_t socket_mcast_send(int s, const void *buf, size_t len, const ot_ip6 group, uint16_t port);
#endif

#endif
