/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.
   Some of the stuff below is stolen from Fefes example libowfat httpd.

   $Id$ */

/* System */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WANT_SYSLOGS
#include <syslog.h>
#endif

/* Opentracker */
#include "ot_accesslist.h"
#include "ot_config.h"
#include "ot_hex.h"
#include "ot_http.h"
#include "ot_ip.h"
#include "ot_livesync.h"
#include "ot_mutex.h"
#include "ot_random.h"
#include "ot_scan.h"
#include "ot_event.h"
#include "ot_fdstate.h"
#include "ot_socket.h"
#include "ot_stats.h"
#include "ot_udp.h"
#include "trackerlogic.h"

/* Globals */
uint32_t            g_tracker_id;
_Atomic int         g_opentracker_running = 1;
int                 g_self_pipe[2];

static void         panic(const char *routine) __attribute__((noreturn));
static void         panic(const char *routine) {
  fprintf(stderr, "%s: %s\n", routine, strerror(errno));
  exit(111);
}

/* Say we are stopping, wake the loop, and let main do the work on its own
   stack. Everything other than SIGINT falls through and does nothing, which
   is what OT_SIGNAL_WAKE wants: returning from the read is all it is for. */
static void signal_handler(int s) {
  if (s == SIGINT) {
    const char byte  = 0;
    int        saved = errno;

    /* Any new interrupt signal quits the application */
    signal(SIGINT, SIG_DFL);

    /* Tell all other threads to not acquire any new lock on a bucket
       but cancel their operations and return */
    g_opentracker_running = 0;

    (void)!write(g_self_pipe[1], &byte, 1);
    errno = saved;
  }
}

static void defaul_signal_handlers(void) {
  sigset_t signal_mask;
  sigemptyset(&signal_mask);
  sigaddset(&signal_mask, SIGPIPE);
  sigaddset(&signal_mask, SIGHUP);
  sigaddset(&signal_mask, SIGINT);
  sigaddset(&signal_mask, SIGALRM);
  pthread_sigmask(SIG_BLOCK, &signal_mask, NULL);
}

static void install_signal_handlers(void) {
  struct sigaction sa;
  sigset_t         signal_mask;
  sigemptyset(&signal_mask);

  sa.sa_handler = signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if ((sigaction(SIGINT, &sa, NULL) == -1) || (sigaction(SIGALRM, &sa, NULL) == -1) ||
      (sigaction(OT_SIGNAL_WAKE, &sa, NULL) == -1))
    panic("install_signal_handlers");

  sigaddset(&signal_mask, SIGINT);
  pthread_sigmask(SIG_UNBLOCK, &signal_mask, NULL);
}


static ssize_t header_complete(char *request, ssize_t byte_count) {
  ssize_t i = 0, state = 0;

  for (i = 1; i < byte_count; i += 2)
    if (request[i] <= 13) {
      i--;
      for (state = 0; i < byte_count; ++i) {
        char c = request[i];
        if (c == '\r' || c == '\n')
          state = (state >> 2) | ((c << 6) & 0xc0);
        else
          break;
        if (state >= 0xa0 || state == 0x99)
          return i + 1;
      }
    }
  return 0;
}

static void handle_read(const int64_t sock, struct ot_workstruct *ws) {
  struct http_data *cookie     = fdstate_cookie(sock);
  ssize_t           byte_count = read((int)sock, ws->inbuf, G_INBUF_SIZE);

  if (byte_count == 0 || (byte_count == -1 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
    http_close(sock);
    return;
  }

  if (byte_count == -1)
    return;

  ws->request      = NULL;
  ws->request_size = 0;
  ws->header_size  = 0;
  ws->keep_alive   = 0;

  /* If we get the whole request in one packet, handle it without copying */
  if (!cookie->request.data) {
    if ((ws->header_size = header_complete(ws->inbuf, byte_count))) {
      ws->request      = ws->inbuf;
      ws->request_size = byte_count;
      http_handle_request(sock, ws);
    } else if (buf_cat(&cookie->request, ws->inbuf, (size_t)byte_count))
      http_close(sock);
    return;
  }

  if (buf_cat(&cookie->request, ws->inbuf, (size_t)byte_count) || cookie->request.size > G_INBUF_SIZE) {
    http_issue_error(sock, ws, CODE_HTTPERROR_500);
    return;
  }

  while ((ws->header_size = header_complete(cookie->request.data, (ssize_t)cookie->request.size))) {
    ws->request      = cookie->request.data;
    ws->request_size = (ssize_t)cookie->request.size;
    http_handle_request(sock, ws);
#ifdef WANT_KEEPALIVE
    if (!ws->keep_alive)
#endif
      return;
  }
}

static void handle_write(const int64_t sock) {
  struct http_data *cookie     = fdstate_cookie(sock);
  int               chunked    = 0;
  int               keep_alive = 0;

  if (cookie) {
    chunked    = (cookie->flag & STRUCT_HTTP_FLAG_CHUNKED_IN_TRANSFER) != 0;
    keep_alive = (cookie->flag & STRUCT_HTTP_FLAG_KEEPALIVE) != 0;

    if (cookie->batch) {
      if (batch_send(sock, cookie->batch) == BATCH_FAILED) {
        http_close(sock);
        return;
      }
      if (batch_pending(cookie->batch))
        return;
    }
  }

  /* In a chunked transfer, wait for the next piece once everything queued has gone out */
  if (chunked)
    http_interest_set(sock, cookie, 0);
  else if (keep_alive) {
    /* The reply is out and the client asked to keep the connection, so go
       back to waiting for the next request */
    http_interest_set(sock, cookie, EVENT_IN);
    fdstate_set_expiry(sock, time_future_seconds(OT_CLIENT_TIMEOUT));
  } else
    http_close(sock);
}

/* The fast path, assuming that the complete request has usually arrived by the time a
   connection is accepted, so it is answered here outside the event loop. The more load
   a tracker has, the more likely it is that by the time it accepts, the roundtrip to
   the peer has completed.
   If the request could not be completely handled, the stack cookie is promoted to heap
   and the connection handed over to the event loop to finish */
static void handle_accept(const int64_t serversocket, struct ot_workstruct *ws) {
  int64_t  sock;
  ot_ip6   ip;
  uint16_t port;

  while ((sock = socket_accept(serversocket, ip, &port)) != -1) {
    struct http_data cookie;
    uint32_t         generation;

    memset(&cookie, 0, sizeof(cookie));
    memcpy(cookie.ip, ip, sizeof(ot_ip6));
    cookie.interest = EVENT_IN;
    cookie.flag     = STRUCT_HTTP_FLAG_ONSTACK;

    generation = fdstate_open(sock, &cookie, time_future_seconds(OT_CLIENT_TIMEOUT));
    if (!fdstate_claim((int)sock, generation)) {
      fdstate_close(sock);
      event_close((int)sock);
      continue;
    }

    stats_issue_event(ws, EVENT_ACCEPT, FLAG_TCP, (uintptr_t)ip);

    handle_read(sock, ws);

    /* Gone already if it was answered and closed inline */
    if (fdstate_generation((int)sock) != generation)
      continue;

    if (http_adopt(sock, &cookie) == -1)
      http_close(sock);
    else
      fdstate_release((int)sock);
  }
}

/* How many ready descriptors one wait hands back at a time */
#define OT_EVENT_BATCH 512

static void *server_mainloop(void *args) {
  struct ot_workstruct ws;
  time_t               next_timeout_check = time_future_seconds(OT_CLIENT_TIMEOUT_CHECKINTERVAL);
  struct iovec        *iovector;
  size_t               iovec_entries;
  int                  is_partial;

  (void)args;

  /* Initialize our "thread local storage" */
  memset(&ws, 0, sizeof(ws));
  stats_counters_register(&ws);
  ws.inbuf  = malloc(G_INBUF_SIZE);
  ws.outbuf = malloc(G_OUTBUF_SIZE);
#ifdef _DEBUG_HTTPERROR
  ws.debugbuf = malloc(G_DEBUGBUF_SIZE);
#endif

  if (!ws.inbuf || !ws.outbuf)
    panic("Initializing worker failed");

  random_bytes(ws.rand48_state, sizeof(ws.rand48_state));

  while (g_opentracker_running) {
    ot_event ready[OT_EVENT_BATCH];
    int64_t  sock;
    int      count, i;

    count = event_wait(ready, OT_EVENT_BATCH, OT_CLIENT_TIMEOUT_CHECKINTERVAL * 1000);

    for (i = 0; i < count; ++i) {
      const void *cookie;

      sock = ready[i].fd;
      /* A descriptor closed earlier in this same batch may already have been
         handed out again by accept, so an event is only ours if the
         generation it was registered under is still the one in place */
      if (fdstate_generation((int)sock) != ready[i].generation)
        continue;
      cookie = fdstate_cookie((int)sock);

      if ((intptr_t)cookie == FLAG_TCP)
        handle_accept(sock, &ws);
      else if ((intptr_t)cookie == FLAG_UDP)
        handle_udp6(sock, &ws);
      else if ((intptr_t)cookie == FLAG_SELFPIPE)
        while (read((int)sock, ws.inbuf, G_INBUF_SIZE) > 0)
          ;
      else {
        if (ready[i].what & EVENT_IN)
          handle_read(sock, &ws);
        /* The read may have closed it, so look again before writing */
        if ((ready[i].what & EVENT_OUT) && fdstate_generation((int)sock) == ready[i].generation)
          handle_write(sock);
      }
    }

    while ((sock = mutex_workqueue_popresult(&iovec_entries, &iovector, &is_partial)) != -1)
      http_sendiovecdata(sock, &ws, iovec_entries, iovector, is_partial);

    if (time_now_seconds() > next_timeout_check) {
      int cursor = 0;

      while ((sock = fdstate_next_expired(time_now_seconds(), &cursor)) != -1)
        http_close(sock);
      next_timeout_check = time_future_seconds(OT_CLIENT_TIMEOUT_CHECKINTERVAL);
    }

    livesync_ticker();
  }

  /* This work struct is about to go out of scope, so hand its tally over
     before anything can read it there */
  stats_counters_retire(&ws);

  free(ws.inbuf);
  free(ws.outbuf);
#ifdef _DEBUG_HTTPERROR
  free(ws.debugbuf);
#endif
  return 0;
}


/* A group of sockets sharing one address only spreads datagrams if every
   member asked for it before binding, the first one included, so whether
   this entry will have workers has to be known here. */
static socket_sharing listen_sharing_for(const ot_listen *entry) {
  if (entry->proto == FLAG_UDP && entry->workers > 1 && socket_can_balance())
    return SOCKET_BALANCED;
  return entry->shared ? SOCKET_SHARED : SOCKET_EXCLUSIVE;
}

static void listen_bind_one(ot_listen *entry) {
  socket_sharing sharing = listen_sharing_for(entry);

#ifdef _DEBUG
  {
    const char *protos[] = {"TCP", "UDP", "UDP mcast"};
    char  _debug[512];
    int   off  = snprintf(_debug, sizeof(_debug), "Binding socket type %s to address [", protos[entry->proto]);
    off       += ip_format(_debug + off, entry->ip);
    snprintf(_debug + off, sizeof(_debug) - off, "]:%d...", entry->port);
    fputs(_debug, stderr);
  }
#endif

#ifdef WANT_SYNC_LIVE
  if (entry->proto == FLAG_MCA) {
    livesync_bind_mcast(entry->ip, entry->port);
#ifdef _DEBUG
    fputs(" success.\n", stderr);
#endif
    return;
  }
#endif

  if (entry->proto == FLAG_TCP) {
    if ((entry->sock = socket_tcp_listen(entry->ip, entry->port, sharing)) == -1)
      panic("socket_tcp_listen");
    socket_defer_accept((int)entry->sock);
  } else {
    if ((entry->sock = socket_udp_bind(entry->ip, entry->port, sharing)) == -1)
      panic("socket_udp_bind");
  }

  if (event_add((int)entry->sock, EVENT_IN, fdstate_open(entry->sock, (void *)entry->proto, 0)) == -1)
    panic("event_add");

#ifdef _DEBUG
  fputs(" success.\n", stderr);
#endif
}

/* Bound in the order the entries were given.
   Note: On macOS SO_REUSEPORT delivers everything to the socket that bound last. */
static void listen_bind_all(void) {
  size_t     count, i;
  ot_listen *entries = config_listen_entries(&count);

  for (i = 0; i < count; ++i)
    listen_bind_one(entries + i);
}

/* The socket the event loop was using becomes the first worker's. Where the
   kernel spreads datagrams, every further worker binds one of its own, so
   none of them share a receive queue.
   All others read from the first */
static void listen_start_udp_workers(void) {
  size_t     count, i;
  ot_listen *entries = config_listen_entries(&count);

  udp_init();

  for (i = 0; i < count; ++i) {
    ot_listen *entry   = entries + i;
    int        balance = listen_sharing_for(entry) == SOCKET_BALANCED;
    int        worker;

    if (entry->proto != FLAG_UDP || entry->workers <= 0)
      continue;

    event_del((int)entry->sock);
    udp_worker_install(entry->sock);

    for (worker = 1; worker < entry->workers; ++worker) {
      int64_t sock = entry->sock;

      if (balance) {
        sock = socket_udp_bind(entry->ip, entry->port, SOCKET_BALANCED);
        if (sock == -1) {
          fprintf(stderr, "Warning: could not bind another socket for udp worker %d: %s. Sharing the first instead.\n", worker, strerror(errno));
          sock = entry->sock;
        }
      }
      udp_worker_install(sock);
    }
  }
}

void load_state(const char *const state_filename) {
  FILE              *state_filehandle;
  char               inbuf[512];
  ot_hash  infohash;
  uint64_t base, downcount;
  int      consumed;

  state_filehandle = fopen(state_filename, "r");

  if (state_filehandle == NULL) {
    fprintf(stderr, "Warning: Can't open config file: %s.", state_filename);
    return;
  }

  /* We do ignore anything that is not of the form "^[:xdigit:]:\d+:\d+" */
  while (fgets(inbuf, sizeof(inbuf), state_filehandle)) {
    size_t i;

    if (!hex_to_hash(infohash, inbuf))
      continue;
    i = 2 * sizeof(ot_hash);

    if (inbuf[i++] != ':' || !(consumed = scan_uint(inbuf + i, &base, UINT64_MAX)))
      continue;
    i += consumed;
    if (inbuf[i++] != ':' || !(consumed = scan_uint(inbuf + i, &downcount, UINT64_MAX)))
      continue;
    add_torrent_from_saved_state(infohash, base, downcount);
  }

  fclose(state_filehandle);
}

int drop_privileges(const char *const serveruser, const char *const serverdir) {
  struct passwd *pws = NULL;

#ifdef _DEBUG
  if (!geteuid())
    fprintf(stderr, "Dropping to user %s.\n", serveruser);
  if (serverdir)
    fprintf(stderr, "ch%s'ing to directory %s.\n", geteuid() ? "dir" : "root", serverdir);
#endif

  /* Grab pws entry before chrooting */
  pws = getpwnam(serveruser);
  endpwent();

  if (geteuid() == 0) {
    /* Running as root: chroot and drop privileges */
    if (serverdir && chroot(serverdir)) {
      fprintf(stderr, "Could not chroot to %s, because: %s\n", serverdir, strerror(errno));
      return -1;
    }

    if (chdir("/"))
      panic("chdir() failed after chrooting: ");

    /* If we can't find server user, revert to nobody's default uid */
    if (!pws) {
      fprintf(stderr, "Warning: Could not get password entry for %s. Reverting to uid -2.\n", serveruser);
      if (setegid((gid_t)-2) || setgid((gid_t)-2) || setuid((uid_t)-2) || seteuid((uid_t)-2))
        panic("Could not set uid to value -2");
    } else {
      if (setegid(pws->pw_gid) || setgid(pws->pw_gid) || setuid(pws->pw_uid) || seteuid(pws->pw_uid))
        panic("Could not set uid to specified value");
    }

    if (geteuid() == 0 || getegid() == 0)
      panic("Still running with root privileges?!");
  } else {
    /* Normal user, just chdir() */
    if (serverdir && chdir(serverdir)) {
      fprintf(stderr, "Could not chroot to %s, because: %s\n", serverdir, strerror(errno));
      return -1;
    }
  }

  return 0;
}

/* Maintain our copy of the clock. time() on BSDs is very expensive. */
int main(int argc, char **argv) {

  random_init();
  if (fdstate_init() == -1)
    panic("fdstate_init");
  if (event_init() == -1)
    panic("event_init");
  config_parse(argc, argv);

  listen_bind_all();

  defaul_signal_handlers();

#ifdef WANT_SYSLOGS
  openlog("opentracker", 0, LOG_USER);
  setlogmask(LOG_UPTO(LOG_INFO));
#endif

  if (drop_privileges(g_serveruser ? g_serveruser : "nobody", g_serverdir) == -1)
    panic("drop_privileges failed, exiting. Last error");


  /* Create our self pipe which allows us to interrupt mainloops
     wait in case some data is available to send out */
  if (pipe(g_self_pipe) == -1)
    panic("selfpipe failed: ");
  /* Both ends have to be non blocking: the loop drains the read end until it
     is empty, and a worker nudging a full pipe has already made its point */
  socket_set_blocking(g_self_pipe[0], 0);
  socket_set_blocking(g_self_pipe[1], 0);
  if (event_add(g_self_pipe[0], EVENT_IN, fdstate_open(g_self_pipe[0], (void *)FLAG_SELFPIPE, 0)) == -1)
    panic("selfpipe event_add");

  /* Init all sub systems. This call may fail with an exit() */
  trackerlogic_init();

#ifdef _DEBUG_RANDOMTORRENTS
  fprintf(stderr, "DEBUG: Generating %d random peers on random torrents. This may take a while. (Setting RANDOMTORRENTS in trackerlogic.h)\n", RANDOMTORRENTS);
  trackerlogic_add_random_torrents(RANDOMTORRENTS);
  fprintf(stderr, "... done.\n");
#endif

  if (g_statefile)
    load_state(g_statefile);

  install_signal_handlers();

  listen_start_udp_workers();

  server_mainloop(0);
  udp_workers_deinit();

  /* No thread is serving any more, so the teardown can run where a debugger
     and the sanitizers can follow it */
  trackerlogic_deinit();
#ifdef WANT_SYSLOGS
  closelog();
#endif

  event_deinit();
  fdstate_deinit();
  return 0;
}
