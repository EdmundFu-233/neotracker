/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifdef WANT_XDP
#ifndef __linux__
#error "WANT_XDP needs Linux"
#endif

/* System */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/bpf.h>
#include <linux/ethtool.h>
#include <linux/if_link.h>
#include <linux/if_xdp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Opentracker */
#include "ot_ip.h"
#include "ot_socket.h"
#include "ot_stats.h"
#include "ot_udp.h"
#include "ot_worker.h"
#include "ot_xdp.h"
#include "trackerlogic.h"

#ifndef AF_XDP
#define AF_XDP 44
#endif
#ifndef SOL_XDP
#define SOL_XDP 283
#endif

/* Memory is handed back and forth in frames, each with room for one packet.
   Half of them are for requests. 2048 bytes would do, but some drivers only
   go without copying if a frame is a page. */
#define FRAME_SIZE   4096
#define RING_SIZE    2048 /* a power of two */
#define FRAME_COUNT  (2 * RING_SIZE)
#define QUEUES_MAX   64

/* Ethernet, IPv4 without options, or IPv6 without extensions, and UDP */
#define ETHER_SIZE   14
#define IP4_SIZE     20
#define IP6_SIZE     40
#define UDP_SIZE     8
#define HEADERS_ROOM 64 /* more than all of them, and what follows is aligned */

#define ETHER_TYPE   12
#define IP4_PROTOCOL 9
#define IP4_SOURCE   12
#define IP6_PROTOCOL 6
#define IP6_SOURCE   8
#define PROTOCOL_UDP 17
#define TTL          64

/* The kernel wants 256 bytes of a frame in front of a packet. What does not
   fit is left to it. This is more than the longest scrape. */
#define REQUEST_MAX  1700

_Static_assert(REQUEST_MAX <= FRAME_SIZE - 256, "a request has to fit into a frame");
_Static_assert(HEADERS_ROOM + 20 + 6 * OT_MAX_PEERS_UDP4 <= FRAME_SIZE && HEADERS_ROOM + 20 + 18 * OT_MAX_PEERS_UDP6 <= FRAME_SIZE,
               "a reply has to fit into a frame");

/* One side writes entries and moves the producer, the other reads them and
   moves the consumer. Which one is us depends on the ring. */
typedef struct {
  uint32_t *producer, *consumer, *flags;
  void     *entries;
  uint32_t  ours; /* the index we move, as far as we have come */
  void     *memory;
  size_t    size;
} xdp_ring;

typedef struct {
  int              sock, zerocopy;
  xdp_ring         rx, fill, tx, done;
  uint8_t         *frames;
  uint64_t         unused[RING_SIZE]; /* frames for replies */
  int              unused_count;
  _Atomic uint64_t malformed;
} xdp_queue;

/* What is attached to one interface */
typedef struct {
  int        program, sockets, link, native;
  int        native_error; /* why the driver does not run it */
  int        gate_map;
  uint32_t  *gate; /* shared with the program: whether we take anything */
  int        queue_count;
  xdp_queue *queues[QUEUES_MAX];
} xdp_port;

static xdp_port **g_ports;
static int        g_port_count;

/* ------------------------------------------------------------- the program */

static int bpf(int command, union bpf_attr *attr) { return (int)syscall(__NR_bpf, command, attr, sizeof(*attr)); }

static int map_new(uint32_t type, uint32_t value_size, uint32_t entries, uint32_t flags) {
  union bpf_attr attr;

  memset(&attr, 0, sizeof(attr));
  attr.map_type    = type;
  attr.key_size    = sizeof(uint32_t);
  attr.value_size  = value_size;
  attr.max_entries = entries;
  attr.map_flags   = flags;
  return bpf(BPF_MAP_CREATE, &attr);
}

typedef struct {
  struct bpf_insn code[96];
  int             count;
} xdp_program;

/* Jumps to places not yet written carry one of these until they are */
enum { TO_PASS = 0x7001, TO_IP6, TO_TAKE };

static void emit(xdp_program *p, uint8_t code, uint8_t dst, uint8_t src, int16_t off, int32_t imm) {
  struct bpf_insn insn = {.code = code, .dst_reg = dst, .src_reg = src, .off = off, .imm = imm};
  p->code[p->count++]  = insn;
}

static void emit_label(xdp_program *p, int label) {
  int i;
  for (i = 0; i < p->count; ++i)
    if (BPF_CLASS(p->code[i].code) == BPF_JMP || BPF_CLASS(p->code[i].code) == BPF_JMP32)
      if (p->code[i].off == label)
        p->code[i].off = (int16_t)(p->count - i - 1);
}

/* r2 = what is at this offset of the packet */
static void emit_load(xdp_program *p, uint8_t size, int offset) { emit(p, BPF_LDX | BPF_MEM | size, BPF_REG_2, BPF_REG_7, (int16_t)offset, 0); }

/* 32 bit wide, an immediate would have its sign extended otherwise */
static void emit_unless(xdp_program *p, uint32_t value, int label) { emit(p, BPF_JMP32 | BPF_JNE | BPF_K, BPF_REG_2, 0, (int16_t)label, (int32_t)value); }

/* The packet has at least this many bytes, or it is not for us */
static void emit_bounds(xdp_program *p, int length) {
  emit(p, BPF_ALU64 | BPF_MOV | BPF_X, BPF_REG_1, BPF_REG_7, 0, 0);
  emit(p, BPF_ALU64 | BPF_ADD | BPF_K, BPF_REG_1, 0, 0, length);
  emit(p, BPF_JMP | BPF_JGT | BPF_X, BPF_REG_1, BPF_REG_8, TO_PASS, 0);
}

static void emit_map(xdp_program *p, uint8_t dst, uint8_t kind, int map) {
  emit(p, BPF_LD | BPF_DW | BPF_IMM, dst, kind, 0, map);
  emit(p, 0, 0, 0, 0, 0);
}

static void emit_unless_address(xdp_program *p, int offset, const uint8_t *address, size_t length) {
  size_t   i;
  uint32_t word;

  for (i = 0; i < length; i += sizeof(word)) {
    memcpy(&word, address + i, sizeof(word));
    emit_load(p, BPF_W, offset + (int)i);
    emit_unless(p, word, TO_PASS);
  }
}

/* Assembled here, so that building the tracker takes a C compiler and nothing
   else. It is short enough to be read in this form. */
static void program_write(xdp_program *p, const ot_ip6 ip, uint16_t port, int gate, int sockets) {
  static const uint8_t any[16];
  const uint8_t       *address = (const uint8_t *)ip;
  int                  is_v4 = ip_is_v4mapped(ip), any_v4 = is_v4 && !memcmp(address + 12, any, 4), any_v6 = !memcmp(address, any, 16);

  p->count = 0;
  emit(p, BPF_ALU64 | BPF_MOV | BPF_X, BPF_REG_6, BPF_REG_1, 0, 0);
  emit(p, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_7, BPF_REG_6, offsetof(struct xdp_md, data), 0);
  emit(p, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_8, BPF_REG_6, offsetof(struct xdp_md, data_end), 0);

  /* Is the gate open? */
  emit_map(p, BPF_REG_1, BPF_PSEUDO_MAP_VALUE, gate);
  emit(p, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_1, BPF_REG_1, 0, 0);
  emit(p, BPF_JMP32 | BPF_JEQ | BPF_K, BPF_REG_1, 0, TO_PASS, 0);

  /* Neither too short nor too long */
  emit_bounds(p, ETHER_SIZE + IP4_SIZE + UDP_SIZE);
  emit(p, BPF_ALU64 | BPF_MOV | BPF_X, BPF_REG_1, BPF_REG_7, 0, 0);
  emit(p, BPF_ALU64 | BPF_ADD | BPF_K, BPF_REG_1, 0, 0, REQUEST_MAX);
  emit(p, BPF_JMP | BPF_JGT | BPF_X, BPF_REG_8, BPF_REG_1, TO_PASS, 0);

  /* Not to a group of hosts */
  emit_load(p, BPF_B, 0);
  emit(p, BPF_ALU64 | BPF_AND | BPF_K, BPF_REG_2, 0, 0, 1);
  emit_unless(p, 0, TO_PASS);

  emit_load(p, BPF_H, ETHER_TYPE);
  emit_unless(p, htons(0x0800), TO_IP6);

  if (is_v4 || any_v6) {
    emit_load(p, BPF_B, ETHER_SIZE); /* version 4, and no options */
    emit_unless(p, 0x45, TO_PASS);
    emit_load(p, BPF_B, ETHER_SIZE + IP4_PROTOCOL);
    emit_unless(p, PROTOCOL_UDP, TO_PASS);
    emit_load(p, BPF_H, ETHER_SIZE + 6); /* no fragment, neither first nor later */
    emit(p, BPF_ALU64 | BPF_AND | BPF_K, BPF_REG_2, 0, 0, htons(0x3fff));
    emit_unless(p, 0, TO_PASS);
    if (is_v4 && !any_v4)
      emit_unless_address(p, ETHER_SIZE + IP4_SOURCE + 4, address + 12, 4);
    emit_load(p, BPF_H, ETHER_SIZE + IP4_SIZE + 2);
    emit_unless(p, htons(port), TO_PASS);
    emit(p, BPF_JMP | BPF_JA, 0, 0, TO_TAKE, 0);
  } else
    emit(p, BPF_JMP | BPF_JA, 0, 0, TO_PASS, 0);

  emit_label(p, TO_IP6);
  if (!is_v4) {
    emit_unless(p, htons(0x86dd), TO_PASS);
    emit_bounds(p, ETHER_SIZE + IP6_SIZE + UDP_SIZE);
    emit_load(p, BPF_B, ETHER_SIZE + IP6_PROTOCOL);
    emit_unless(p, PROTOCOL_UDP, TO_PASS);
    if (!any_v6)
      emit_unless_address(p, ETHER_SIZE + IP6_SOURCE + 16, address, 16);
    emit_load(p, BPF_H, ETHER_SIZE + IP6_SIZE + 2);
    emit_unless(p, htons(port), TO_PASS);
  } else
    emit(p, BPF_JMP | BPF_JA, 0, 0, TO_PASS, 0);

  /* To the socket of this queue, and to the kernel if it has none */
  emit_label(p, TO_TAKE);
  emit(p, BPF_LDX | BPF_MEM | BPF_W, BPF_REG_2, BPF_REG_6, offsetof(struct xdp_md, rx_queue_index), 0);
  emit_map(p, BPF_REG_1, BPF_PSEUDO_MAP_FD, sockets);
  emit(p, BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_3, 0, 0, XDP_PASS);
  emit(p, BPF_JMP | BPF_CALL, 0, 0, 0, BPF_FUNC_redirect_map);
  emit(p, BPF_JMP | BPF_EXIT, 0, 0, 0, 0);

  emit_label(p, TO_PASS);
  emit(p, BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_0, 0, 0, XDP_PASS);
  emit(p, BPF_JMP | BPF_EXIT, 0, 0, 0, 0);
}

static int program_load(const xdp_program *p) {
  union bpf_attr attr;
  int            fd;

  memset(&attr, 0, sizeof(attr));
  attr.prog_type            = BPF_PROG_TYPE_XDP;
  attr.expected_attach_type = BPF_XDP;
  attr.insns                = (uintptr_t)p->code;
  attr.insn_cnt             = (uint32_t)p->count;
  attr.license              = (uintptr_t) "Beerware";
  memcpy(attr.prog_name, "opentracker", sizeof("opentracker"));
  fd = bpf(BPF_PROG_LOAD, &attr);

#ifdef _DEBUG
  if (fd == -1) {
    int          saved = errno;
    static char  log[65536];
    attr.log_buf   = (uintptr_t)log;
    attr.log_size  = sizeof(log);
    attr.log_level = 1;
    bpf(BPF_PROG_LOAD, &attr);
    fprintf(stderr, "%s\n", log);
    errno = saved;
  }
#endif
  return fd;
}

/* A link takes the program off the interface when its last descriptor is
   closed, and the kernel does that for a process that crashed as well. */
static int program_attach(int program, unsigned int interface, uint32_t mode) {
  union bpf_attr attr;

  memset(&attr, 0, sizeof(attr));
  attr.link_create.prog_fd        = (uint32_t)program;
  attr.link_create.target_ifindex = interface;
  attr.link_create.attach_type    = BPF_XDP;
  attr.link_create.flags          = mode;
  return bpf(BPF_LINK_CREATE, &attr);
}

/* --------------------------------------------------------------- the rings */

static uint32_t index_read(const uint32_t *index) { return __atomic_load_n(index, __ATOMIC_ACQUIRE); }
static void     index_write(uint32_t *index, uint32_t value) { __atomic_store_n(index, value, __ATOMIC_RELEASE); }
static int      ring_wants_wakeup(const xdp_ring *ring) { return __atomic_load_n(ring->flags, __ATOMIC_RELAXED) & XDP_RING_NEED_WAKEUP; }

static struct xdp_desc *ring_packet(const xdp_ring *ring, uint32_t index) { return (struct xdp_desc *)ring->entries + (index & (RING_SIZE - 1)); }
static uint64_t        *ring_frame(const xdp_ring *ring, uint32_t index) { return (uint64_t *)ring->entries + (index & (RING_SIZE - 1)); }

static int ring_map(xdp_ring *ring, int sock, int size_option, off_t where, const struct xdp_ring_offset *offset, size_t entry_size) {
  int   entries = RING_SIZE;
  char *memory;

  if (setsockopt(sock, SOL_XDP, size_option, &entries, sizeof(entries)) == -1)
    return -1;
  ring->size = offset->desc + RING_SIZE * entry_size;
  memory     = mmap(NULL, ring->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, sock, where);
  if (memory == MAP_FAILED)
    return -1;

  ring->memory   = memory;
  ring->producer = (uint32_t *)(memory + offset->producer);
  ring->consumer = (uint32_t *)(memory + offset->consumer);
  ring->flags    = (uint32_t *)(memory + offset->flags);
  ring->entries  = memory + offset->desc;
  return 0;
}

static void ring_unmap(xdp_ring *ring) {
  if (ring->memory)
    munmap(ring->memory, ring->size);
}

static void queue_free(xdp_queue *q) {
  if (!q)
    return;
  ring_unmap(&q->rx);
  ring_unmap(&q->fill);
  ring_unmap(&q->tx);
  ring_unmap(&q->done);
  if (q->sock != -1)
    close(q->sock);
  if (q->frames != MAP_FAILED)
    munmap(q->frames, (size_t)FRAME_COUNT * FRAME_SIZE);
  free(q);
}

static int queue_setup(xdp_queue *q, unsigned int interface, uint32_t index, int native) {
  struct xdp_umem_reg     memory;
  struct xdp_mmap_offsets offsets;
  struct xdp_options      options;
  struct sockaddr_xdp     address;
  socklen_t               length = sizeof(offsets);
  int                     i, tries;

  if ((q->sock = socket(AF_XDP, SOCK_RAW | SOCK_CLOEXEC, 0)) == -1)
    return -1;
  q->frames = mmap(NULL, (size_t)FRAME_COUNT * FRAME_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
  if (q->frames == MAP_FAILED)
    return -1;

  memset(&memory, 0, sizeof(memory));
  memory.addr       = (uintptr_t)q->frames;
  memory.len        = (uint64_t)FRAME_COUNT * FRAME_SIZE;
  memory.chunk_size = FRAME_SIZE;
  if (setsockopt(q->sock, SOL_XDP, XDP_UMEM_REG, &memory, sizeof(memory)) == -1 ||
      getsockopt(q->sock, SOL_XDP, XDP_MMAP_OFFSETS, &offsets, &length) == -1)
    return -1;

  if (ring_map(&q->fill, q->sock, XDP_UMEM_FILL_RING, (off_t)XDP_UMEM_PGOFF_FILL_RING, &offsets.fr, sizeof(uint64_t)) == -1 ||
      ring_map(&q->done, q->sock, XDP_UMEM_COMPLETION_RING, (off_t)XDP_UMEM_PGOFF_COMPLETION_RING, &offsets.cr, sizeof(uint64_t)) == -1 ||
      ring_map(&q->rx, q->sock, XDP_RX_RING, XDP_PGOFF_RX_RING, &offsets.rx, sizeof(struct xdp_desc)) == -1 ||
      ring_map(&q->tx, q->sock, XDP_TX_RING, (off_t)XDP_PGOFF_TX_RING, &offsets.tx, sizeof(struct xdp_desc)) == -1)
    return -1;

  /* The first half of the frames goes to the kernel, to be filled */
  for (i = 0; i < RING_SIZE; ++i)
    *ring_frame(&q->fill, (uint32_t)i) = (uint64_t)i * FRAME_SIZE;
  index_write(q->fill.producer, q->fill.ours = RING_SIZE);
  for (i = 0; i < RING_SIZE; ++i)
    q->unused[q->unused_count++] = (uint64_t)(RING_SIZE + i) * FRAME_SIZE;

  memset(&address, 0, sizeof(address));
  address.sxdp_family   = AF_XDP;
  address.sxdp_ifindex  = interface;
  address.sxdp_queue_id = index;
  /* The kernel sees for itself whether the driver can do without copying, but
     a driver that is not running the program will not be asked for packets */
  address.sxdp_flags    = XDP_USE_NEED_WAKEUP | (native ? 0 : XDP_COPY);
  /* Somebody who just left the queue may not be quite gone */
  for (tries = 0; bind(q->sock, (struct sockaddr *)&address, sizeof(address)) == -1; ++tries) {
    if (errno != EBUSY || tries == 50)
      return -1;
    usleep(10000);
  }

  length = sizeof(options);
  if (!getsockopt(q->sock, SOL_XDP, XDP_OPTIONS, &options, &length))
    q->zerocopy = !!(options.flags & XDP_OPTIONS_ZEROCOPY);
  return 0;
}

static xdp_queue *queue_new(unsigned int interface, uint32_t index, int native) {
  xdp_queue *q = calloc(1, sizeof(*q));

  if (!q)
    return NULL;
  q->sock   = -1;
  q->frames = MAP_FAILED;
  if (queue_setup(q, interface, index, native) == -1) {
    int saved = errno;
    queue_free(q);
    errno = saved;
    return NULL;
  }
  return q;
}

/* ------------------------------------------------------------- the packets */

/* Sums of 16 bit words with the carry added back in come out the same in
   either byte order, so everything can stay the way it is on the wire */
static uint64_t checksum_add(uint64_t sum, const void *data, size_t length) {
  const uint8_t *at = data;
  uint32_t       word;
  uint16_t       rest = 0;

  for (; length >= sizeof(word); at += sizeof(word), length -= sizeof(word)) {
    memcpy(&word, at, sizeof(word));
    sum += word;
  }
  if (length >= sizeof(rest)) {
    memcpy(&rest, at, sizeof(rest));
    sum    += rest;
    at     += sizeof(rest);
    length -= sizeof(rest);
    rest    = 0;
  }
  if (length) {
    memcpy(&rest, at, 1);
    sum += rest;
  }
  return sum;
}

static uint16_t checksum_finish(uint64_t sum) {
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

/* Over both addresses, the protocol, and the udp header with all that follows.
   This is 0 if there was a correct checksum in it. */
static uint16_t udp_checksum(const uint8_t *addresses, size_t addresses_size, const uint8_t *udp, size_t size) {
  uint64_t sum = checksum_add((uint64_t)htons(PROTOCOL_UDP) + htons((uint16_t)size), addresses, addresses_size);
  return checksum_finish(checksum_add(sum, udp, size));
}

static uint16_t read16(const uint8_t *at) {
  uint16_t value;
  memcpy(&value, at, sizeof(value));
  return ntohs(value);
}

static void write16(uint8_t *at, uint16_t value) {
  value = htons(value);
  memcpy(at, &value, sizeof(value));
}

typedef struct {
  uint8_t *frame;
  uint8_t *udp;
  size_t   request_size;
  int      is_v6;
  ot_ip6   remoteip;
} xdp_request;

/* The program has looked at some of this already, but the kernel has not, and
   it is the one who checks that a packet is sound otherwise */
static int request_read(xdp_request *r, uint8_t *frame, size_t size) {
  uint8_t *ip = frame + ETHER_SIZE;
  size_t   ip_size, udp_size;

  if (size < ETHER_SIZE + IP4_SIZE + UDP_SIZE)
    return 0;
  size     -= ETHER_SIZE;
  r->frame  = frame;
  r->is_v6  = read16(frame + ETHER_TYPE) == 0x86dd;

  if (r->is_v6) {
    if (size < IP6_SIZE + UDP_SIZE || (ip_size = IP6_SIZE + (size_t)read16(ip + 4)) > size || ip_size < IP6_SIZE + UDP_SIZE)
      return 0;
    memcpy(r->remoteip, ip + IP6_SOURCE, sizeof(ot_ip6));
    r->udp   = ip + IP6_SIZE;
    udp_size = ip_size - IP6_SIZE;
  } else {
    if ((ip_size = read16(ip + 2)) > size || ip_size < IP4_SIZE + UDP_SIZE || checksum_finish(checksum_add(0, ip, IP4_SIZE)))
      return 0;
    memcpy(r->remoteip, ip_v4mapped_prefix, sizeof(ip_v4mapped_prefix));
    memcpy(r->remoteip + sizeof(ip_v4mapped_prefix), ip + IP4_SOURCE, 4);
    r->udp   = ip + IP4_SIZE;
    udp_size = ip_size - IP4_SIZE;
  }

  if (read16(r->udp + 4) < UDP_SIZE || read16(r->udp + 4) > udp_size || !read16(r->udp))
    return 0;
  udp_size        = read16(r->udp + 4);
  r->request_size = udp_size - UDP_SIZE;

  /* None at all is allowed in IPv4 */
  if (!read16(r->udp + 6))
    return !r->is_v6;
  return r->is_v6 ? !udp_checksum(ip + IP6_SOURCE, 32, r->udp, udp_size) : !udp_checksum(ip + IP4_SOURCE, 8, r->udp, udp_size);
}

/* Write everything that goes in front of a reply, which is sent back to where
   the request came from: the same router, if there was one. So there is no need
   to know about routes and neighbours. Returns where the packet starts. */
static uint8_t *reply_address(uint8_t *reply, size_t reply_size, const xdp_request *r) {
  size_t         udp_size   = UDP_SIZE + reply_size;
  uint8_t       *udp        = reply - UDP_SIZE;
  uint8_t       *ip         = udp - (r->is_v6 ? IP6_SIZE : IP4_SIZE);
  uint8_t       *ether      = ip - ETHER_SIZE;
  const uint8_t *request_ip = r->frame + ETHER_SIZE;
  uint16_t       checksum;

  memcpy(ether, r->frame + 6, 6);
  memcpy(ether + 6, r->frame, 6);
  memcpy(ether + ETHER_TYPE, r->frame + ETHER_TYPE, 2);

  memcpy(udp, r->udp + 2, 2);
  memcpy(udp + 2, r->udp, 2);
  write16(udp + 4, (uint16_t)udp_size);
  write16(udp + 6, 0);

  if (r->is_v6) {
    memset(ip, 0, 8);
    ip[0] = 0x60;
    write16(ip + 4, (uint16_t)udp_size);
    ip[IP6_PROTOCOL] = PROTOCOL_UDP;
    ip[7]            = TTL;
    memcpy(ip + IP6_SOURCE, request_ip + IP6_SOURCE + 16, 16);
    memcpy(ip + IP6_SOURCE + 16, request_ip + IP6_SOURCE, 16);
    checksum = udp_checksum(ip + IP6_SOURCE, 32, udp, udp_size);
  } else {
    memset(ip, 0, 12);
    ip[0] = 0x45;
    write16(ip + 2, (uint16_t)(IP4_SIZE + udp_size));
    ip[6]            = 0x40; /* do not fragment, so it needs no id */
    ip[8]            = TTL;
    ip[IP4_PROTOCOL] = PROTOCOL_UDP;
    memcpy(ip + IP4_SOURCE, request_ip + IP4_SOURCE + 4, 4);
    memcpy(ip + IP4_SOURCE + 4, request_ip + IP4_SOURCE, 4);
    checksum = checksum_finish(checksum_add(0, ip, IP4_SIZE));
    memcpy(ip + 10, &checksum, sizeof(checksum));
    checksum = udp_checksum(ip + IP4_SOURCE, 8, udp, udp_size);
  }

  /* 0 would mean that there is none */
  if (!checksum)
    checksum = 0xffff;
  memcpy(udp + 6, &checksum, sizeof(checksum));
  return ether;
}

/* ------------------------------------------------------------- the workers */

/* Take back the frames of replies that have left */
static void queue_reclaim(xdp_queue *q) {
  uint32_t left = index_read(q->done.producer) - q->done.ours;

  if (!left)
    return;
  while (left--)
    q->unused[q->unused_count++] = *ring_frame(&q->done, q->done.ours++) & ~(uint64_t)(FRAME_SIZE - 1);
  index_write(q->done.consumer, q->done.ours);
}

static int queue_has_unsent(const xdp_queue *q) { return index_read(q->tx.consumer) != q->tx.ours; }

/* Without zero copy the kernel sends from within this call, and not more than
   32 packets at a time. If the card has no room, the rest has to wait. */
static void queue_send(xdp_queue *q) {
  int tries;

  for (tries = 0; tries < 4 && ring_wants_wakeup(&q->tx) && queue_has_unsent(q); ++tries) {
    if (sendto(q->sock, NULL, 0, MSG_DONTWAIT, NULL, 0) == -1 && errno != EAGAIN && errno != EINTR)
      break;
    if (q->zerocopy)
      break;
  }
}

static int queue_serve(xdp_queue *q, struct ot_workstruct *ws) {
  char          *inbuf = ws->inbuf, *outbuf = ws->outbuf;
  xdp_request    requests[OT_SOCKET_BATCH];
  const uint8_t *hashes[OT_SOCKET_BATCH];
  uint64_t       received_at, handled_at;
  uint32_t       arrived = index_read(q->rx.producer) - q->rx.ours, i;
  int            received = 0, hash_count = 0, unsent = 0, r;

  if (!arrived)
    return 0;
  if (arrived > OT_SOCKET_BATCH)
    arrived = OT_SOCKET_BATCH;
  received_at = time_now_ns();
  queue_reclaim(q);

  for (i = 0; i < arrived; ++i)
    __builtin_prefetch(q->frames + ring_packet(&q->rx, q->rx.ours + i)->addr);
  for (i = 0; i < arrived; ++i) {
    const struct xdp_desc *packet = ring_packet(&q->rx, q->rx.ours + i);
    xdp_request           *request = requests + received;

    if (!request_read(request, q->frames + packet->addr, packet->len)) {
      atomic_fetch_add_explicit(&q->malformed, 1, memory_order_relaxed);
      continue;
    }
    if ((hashes[hash_count] = udp_request_hash((const char *)request->udp + UDP_SIZE, request->request_size)))
      ++hash_count;
    ++received;
  }
  if (hash_count > 1)
    udp_prefetch(hashes, hash_count);

  for (r = 0; r < received; ++r) {
    uint8_t         *reply;
    size_t           reply_size;
    uint8_t         *start;
    struct xdp_desc *packet;

    /* Replies do not leave as fast as requests arrive */
    if (!q->unused_count) {
      ++unsent;
      continue;
    }
    reply      = q->frames + q->unused[q->unused_count - 1] + HEADERS_ROOM;
    ws->inbuf  = (char *)requests[r].udp + UDP_SIZE;
    ws->outbuf = (char *)reply;
    if (!(reply_size = udp_handle_packet(ws, requests[r].remoteip, requests[r].request_size)))
      continue;

    --q->unused_count;
    start           = reply_address(reply, reply_size, requests + r);
    packet          = ring_packet(&q->tx, q->tx.ours++);
    packet->addr    = (uint64_t)(start - q->frames);
    packet->len     = (uint32_t)(reply + reply_size - start);
    packet->options = 0;
  }
  ws->inbuf  = inbuf;
  ws->outbuf = outbuf;

  /* There are as many places in the fill ring as there are frames */
  for (i = 0; i < arrived; ++i)
    *ring_frame(&q->fill, q->fill.ours++) = ring_packet(&q->rx, q->rx.ours++)->addr & ~(uint64_t)(FRAME_SIZE - 1);
  index_write(q->rx.consumer, q->rx.ours);
  index_write(q->fill.producer, q->fill.ours);
  if (q->zerocopy && ring_wants_wakeup(&q->fill))
    recvfrom(q->sock, NULL, 0, MSG_DONTWAIT, NULL, NULL);

  handled_at = time_now_ns();
  index_write(q->tx.producer, q->tx.ours);
  queue_send(q);
  if (received)
    stats_udp_batch(ws, received, unsent, handled_at - received_at, time_now_ns() - handled_at);
  return (int)arrived;
}

static xdp_queue *queue_find(int64_t sock) {
  int i, j;

  for (i = 0; i < g_port_count; ++i)
    for (j = 0; j < g_ports[i]->queue_count; ++j)
      if (g_ports[i]->queues[j]->sock == sock)
        return g_ports[i]->queues[j];
  return NULL;
}

static void xdp_run(struct ot_worker *me) {
  xdp_queue       *q      = queue_find(me->sock);
  udp_gather_state gather = {time_now_ns(), 0};

  while (g_opentracker_running) {
    struct pollfd wait     = {q->sock, POLLIN, 0};
    int           received = queue_serve(q, &me->ws);

    if (received) {
      if (g_udp_gather_us)
        udp_gather(&gather, received);
      continue;
    }

    /* This also sends what could not be sent before, so do not wait for a
       request while there is some of that */
    if (poll(&wait, 1, queue_has_unsent(q) && !q->zerocopy ? 1 : -1) == 1 && (wait.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      fprintf(stderr, "Warning: the interface of an xdp worker is gone, and so is the worker.\n");
      return;
    }
  }
}

/* --------------------------------------------------------------- interface */

static int interface_queues(const char *interface) {
  struct ethtool_channels channels;
  struct ifreq            request;
  int                     sock = socket(AF_INET, SOCK_DGRAM, 0), count = 1;

  if (sock == -1)
    return 1;
  memset(&channels, 0, sizeof(channels));
  memset(&request, 0, sizeof(request));
  channels.cmd     = ETHTOOL_GCHANNELS;
  request.ifr_data = (void *)&channels;
  strncpy(request.ifr_name, interface, IFNAMSIZ - 1);
  if (!ioctl(sock, SIOCETHTOOL, &request) && channels.rx_count + channels.combined_count)
    count = (int)(channels.rx_count + channels.combined_count);
  close(sock);
  return count < QUEUES_MAX ? count : QUEUES_MAX;
}

static void port_free(xdp_port *port) {
  int i;

  /* The program first, or it would have packets for queues that are gone */
  if (port->link != -1)
    close(port->link);
  for (i = 0; i < port->queue_count; ++i)
    queue_free(port->queues[i]);
  if (port->program != -1)
    close(port->program);
  if (port->sockets != -1)
    close(port->sockets);
  if (port->gate != MAP_FAILED)
    munmap(port->gate, (size_t)sysconf(_SC_PAGESIZE));
  if (port->gate_map != -1)
    close(port->gate_map);
  free(port);
}

static const char *port_setup(xdp_port *port, unsigned int interface, int queues, const ot_ip6 ip, uint16_t listen_port) {
  xdp_program program;
  int         i;

  if ((port->gate_map = map_new(BPF_MAP_TYPE_ARRAY, sizeof(uint64_t), 1, BPF_F_MMAPABLE)) == -1)
    return "could not create a bpf map";
  port->gate = mmap(NULL, (size_t)sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE, MAP_SHARED, port->gate_map, 0);
  if (port->gate == MAP_FAILED)
    return "could not map a bpf map";
  if ((port->sockets = map_new(BPF_MAP_TYPE_XSKMAP, sizeof(uint32_t), (uint32_t)queues, 0)) == -1)
    return "could not create a map of sockets";

  program_write(&program, ip, listen_port, port->gate_map, port->sockets);
  if ((port->program = program_load(&program)) == -1)
    return "could not load the program";

  if ((port->link = program_attach(port->program, interface, XDP_FLAGS_DRV_MODE)) != -1)
    port->native = 1;
  else {
    port->native_error = errno;
    if (errno == EBUSY || (port->link = program_attach(port->program, interface, XDP_FLAGS_SKB_MODE)) == -1)
      return "could not attach the program";
  }

  for (i = 0; i < queues; ++i) {
    union bpf_attr attr;
    uint32_t       key = (uint32_t)i, value;

    if (!(port->queues[i] = queue_new(interface, key, port->native)))
      return "could not open a queue";
    ++port->queue_count;

    value = (uint32_t)port->queues[i]->sock;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)port->sockets;
    attr.key    = (uintptr_t)&key;
    attr.value  = (uintptr_t)&value;
    if (bpf(BPF_MAP_UPDATE_ELEM, &attr) == -1)
      return "could not enter a queue into the map";
  }
  return NULL;
}

int xdp_open(const char *interface, const ot_ip6 ip, uint16_t listen_port) {
  xdp_port    *port    = calloc(1, sizeof(*port)), **grown;
  unsigned int index   = if_nametoindex(interface);
  const char  *failure = index ? "out of memory" : "there is no such interface";

  if (port) {
    port->program = port->sockets = port->link = port->gate_map = -1;
    port->gate                                                  = MAP_FAILED;

    if (index && !(failure = port_setup(port, index, interface_queues(interface), ip, listen_port))) {
      if ((grown = realloc(g_ports, (size_t)(g_port_count + 1) * sizeof(*g_ports)))) {
        g_ports                 = grown;
        g_ports[g_port_count++] = port;
        fprintf(stderr, "Taking udp port %d from %s by xdp: %d queue%s, %s, %s.\n", listen_port, interface, port->queue_count,
                port->queue_count == 1 ? "" : "s", port->native ? "native" : "generic", port->queues[0]->zerocopy ? "zero copy" : "copying");
        if (!port->native)
          fprintf(stderr, "Warning: the driver of %s does not run the program itself: %s. Its mtu may be too large, or it has too many queues.\n", interface,
                  strerror(port->native_error));
        return 0;
      }
      failure = "out of memory";
    }
  }

  fprintf(stderr, "Warning: no xdp on %s, %s: %s. Its requests take the usual way.\n", interface, failure, strerror(errno));
  if (port)
    port_free(port);
  return -1;
}

static void gates_set(uint32_t open) {
  int i;
  for (i = 0; i < g_port_count; ++i)
    __atomic_store_n(g_ports[i]->gate, open, __ATOMIC_RELEASE);
}

void xdp_start(void) {
  int i, j;

  for (i = 0; i < g_port_count; ++i)
    for (j = 0; j < g_ports[i]->queue_count; ++j)
      if (worker_start(xdp_run, g_ports[i]->queues[j]->sock) == -1) {
        /* A queue nobody reads would swallow requests */
        fprintf(stderr, "Warning: could not start an xdp worker. All requests take the usual way.\n");
        return;
      }
  gates_set(1);
}

void xdp_stop(void) { gates_set(0); }

void xdp_close(void) {
  int i;

  for (i = 0; i < g_port_count; ++i)
    port_free(g_ports[i]);
  free(g_ports);
  g_ports      = NULL;
  g_port_count = 0;
}

void xdp_get_report(ot_xdp_report *report) {
  int i, j;

  memset(report, 0, sizeof(*report));
  for (i = 0; i < g_port_count; ++i)
    for (j = 0; j < g_ports[i]->queue_count; ++j) {
      xdp_queue            *q = g_ports[i]->queues[j];
      struct xdp_statistics counted;
      socklen_t             length = sizeof(counted);

      ++report->queues;
      report->native    += g_ports[i]->native;
      report->zerocopy  += q->zerocopy;
      report->malformed += atomic_load_explicit(&q->malformed, memory_order_relaxed);
      memset(&counted, 0, sizeof(counted));
      if (!getsockopt(q->sock, SOL_XDP, XDP_STATISTICS, &counted, &length))
        report->dropped += counted.rx_dropped + counted.rx_ring_full;
    }
}

#else
typedef int ot_xdp_not_compiled_in; /* a source file may not be empty */
#endif
