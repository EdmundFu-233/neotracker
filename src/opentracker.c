/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.
   Some of the stuff below is stolen from Fefes example libowfat httpd. */

/* System */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <grp.h>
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
#include "ot_iovec.h"
#include "ot_ip.h"
#include "ot_livesync.h"
#include "ot_mutex.h"
#include "ot_workqueue.h"
#include "ot_random.h"
#include "ot_scan.h"
#include "ot_event.h"
#include "ot_fdstate.h"
#include "ot_socket.h"
#include "ot_state.h"
#include "ot_stats.h"
#include "ot_tcp.h"
#include "ot_udp.h"
#include "ot_worker.h"
#include "ot_xdp.h"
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
   stack. Everything other than these two falls through and does nothing, which
   is what OT_SIGNAL_WAKE wants: returning from the read is all it is for. */
static void signal_handler(int s) {
  if (s == SIGINT || s == SIGTERM) {
    const char byte  = 0;
    int        saved = errno;

    /* Any new interrupt signal quits the application, unless that would lose
       the state that is about to be saved */
    signal(SIGINT, g_state_file ? SIG_IGN : SIG_DFL);
    signal(SIGTERM, g_state_file ? SIG_IGN : SIG_DFL);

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

  /* Started by nohup, it would be ignored. The access list's worker waits for
     it, and on some systems never sees it then, not even to stop. */
  signal(SIGHUP, SIG_DFL);
}

static void install_signal_handlers(void) {
  struct sigaction sa;
  sigset_t         signal_mask;
  sigemptyset(&signal_mask);

  sa.sa_handler = signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if ((sigaction(SIGINT, &sa, NULL) == -1) || (sigaction(SIGTERM, &sa, NULL) == -1) || (sigaction(SIGALRM, &sa, NULL) == -1) ||
      (sigaction(OT_SIGNAL_WAKE, &sa, NULL) == -1))
    panic("install_signal_handlers");

  sigaddset(&signal_mask, SIGINT);
  pthread_sigmask(SIG_UNBLOCK, &signal_mask, NULL);
}


/* How many ready descriptors one wait hands back at a time */
#define OT_EVENT_BATCH 512

static void *server_mainloop(void *args) {
  struct ot_workstruct ws;
  time_t               next_timeout_check = time_future_seconds(OT_CLIENT_TIMEOUT_CHECKINTERVAL);
  struct iovec        *iovector;
  size_t               iovec_entries;
  int                  is_partial;
  uint32_t             generation;

  (void)args;

  if (workstruct_init(&ws, G_INBUF_SIZE) == -1)
    panic("Initializing worker failed");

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
        tcp_accept(sock, &ws);
      else if ((intptr_t)cookie == FLAG_UDP)
        handle_udp6(sock, &ws);
      else if ((intptr_t)cookie == FLAG_SELFPIPE)
        while (read((int)sock, ws.inbuf, G_INBUF_SIZE) > 0)
          ;
      else if (fdstate_claim((int)sock, ready[i].generation)) {
        if (ready[i].what & EVENT_IN)
          tcp_read(sock, &ws);
        /* The read may have closed it, so look again before writing */
        if ((ready[i].what & EVENT_OUT) && fdstate_generation((int)sock) == ready[i].generation)
          tcp_write(sock);
        if (fdstate_generation((int)sock) == ready[i].generation)
          fdstate_release((int)sock);
      }
    }

    while ((sock = workqueue_popresult(&iovec_entries, &iovector, &is_partial, &generation)) != -1) {
      if (fdstate_generation((int)sock) != generation) {
        iovec_free(&iovec_entries, &iovector);
        continue;
      }
      http_sendiovecdata(sock, &ws, iovec_entries, iovector, is_partial);
    }

    if (time_is_past(next_timeout_check)) {
      int cursor = 0;

      while ((sock = fdstate_next_expired(time_now_seconds(), &cursor)) != -1)
        http_close(sock);
      next_timeout_check = time_future_seconds(OT_CLIENT_TIMEOUT_CHECKINTERVAL);
    }

    livesync_ticker();
  }

  /* This work struct is about to go out of scope, so hand its tally over
     before anything can read it there */
  workstruct_deinit(&ws);
  return 0;
}


/* A group of sockets sharing one address only spreads datagrams if every
   member asked for it before binding, the first one included, so whether
   this entry will have workers has to be known here. */
static socket_sharing listen_sharing_for(const ot_listen *entry) {
  if (entry->proto != FLAG_MCA && entry->workers > 1 && socket_can_balance())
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

/* If start up tests show that the kernel can spread requests over a group bound
   to one address, every worker gets a socket of its own. If not, they all use
   the first.
   This has to happen before the privileges are dropped. Linux only takes
   sockets into a group that belong to the same user, so one bound later would
   not be given a single datagram, and could not have a port below 1024. */
static void listen_bind_workers(ot_listen *entry) {
  int worker;

  if (listen_sharing_for(entry) != SOCKET_BALANCED)
    return;
  if (!(entry->worker_socks = malloc((size_t)entry->workers * sizeof(*entry->worker_socks))))
    panic("malloc");

  entry->worker_socks[0] = entry->sock;
  for (worker = 1; worker < entry->workers; ++worker) {
    int64_t sock = entry->proto == FLAG_TCP ? socket_tcp_listen(entry->ip, entry->port, SOCKET_BALANCED)
                                            : socket_udp_bind(entry->ip, entry->port, SOCKET_BALANCED);

    if (sock == -1) {
      fprintf(stderr, "Warning: could not bind another socket for %s worker %d: %s. Sharing the first instead.\n", entry->proto == FLAG_TCP ? "tcp" : "udp",
              worker, strerror(errno));
      sock = entry->sock;
    }
    entry->worker_socks[worker] = sock;
  }
}

static void listen_warn_if_taken(const ot_listen *entry) {
  char address[64];

  if (entry->proto != FLAG_UDP || !socket_udp_is_taken(entry->ip, entry->port))
    return;

  address[ip_format(address, entry->ip)] = 0;
  fprintf(stderr, "Warning: udp address [%s]:%d is already in use, by another tracker instance perhaps.\n", address, entry->port);
}

/* Bound in the order the entries were given.
   Note: On macOS SO_REUSEPORT delivers everything to the socket that bound last. */
static void listen_bind_all(void) {
  size_t     count, i;
  ot_listen *entries = config_listen_entries(&count);

  for (i = 0; i < count; ++i)
    listen_warn_if_taken(entries + i);

  for (i = 0; i < count; ++i)
    listen_bind_one(entries + i);

  for (i = 0; i < count; ++i)
    listen_bind_workers(entries + i);

#ifdef WANT_XDP
  for (i = 0; i < count; ++i)
    if (entries[i].xdp)
      xdp_open(entries[i].xdp, entries[i].ip, entries[i].port);
#endif
}

/* The socket the event loop was using is passed to the first worker */
static void listen_start_workers(PROTO_FLAG proto, void (*install)(int64_t sock)) {
  size_t     count, i;
  ot_listen *entries = config_listen_entries(&count);

  for (i = 0; i < count; ++i) {
    ot_listen *entry = entries + i;
    int        worker;

    if (entry->proto != proto || entry->workers <= 0)
      continue;

    event_del((int)entry->sock);
    for (worker = 0; worker < entry->workers; ++worker)
      install(entry->worker_socks ? entry->worker_socks[worker] : entry->sock);

    free(entry->worker_socks);
    entry->worker_socks = NULL;
  }
}

void load_state(const char *const state_filename) {
  FILE              *state_filehandle;
  char               inbuf[512];
  ot_hash  infohash;
  uint64_t touched, downcount;
  int      consumed;

  /* The file records the minute a torrent was last touched, by the clock that
     survives a restart */
  uint64_t now = (uint64_t)time_wall_minutes();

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

    if (inbuf[i++] != ':' || !(consumed = scan_uint(inbuf + i, &touched, now)))
      continue;
    i += consumed;
    if (inbuf[i++] != ':' || !(consumed = scan_uint(inbuf + i, &downcount, SIZE_MAX)))
      continue;
    add_torrent_from_saved_state(infohash, (ot_time)(now - touched), (size_t)downcount);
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
      if (setgroups(0, NULL) || setegid((gid_t)-2) || setgid((gid_t)-2) || setuid((uid_t)-2) || seteuid((uid_t)-2))
        panic("Could not set uid to value -2");
    } else {
      if (setgroups(0, NULL) || setegid(pws->pw_gid) || setgid(pws->pw_gid) || setuid(pws->pw_uid) || seteuid(pws->pw_uid))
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

  /* Before any thread exists, so none of them runs with a signal still at its
     default disposition */
  install_signal_handlers();

  /* Init all sub systems. This call may fail with an exit() */
  trackerlogic_init();

#ifdef _DEBUG_RANDOMTORRENTS
  fprintf(stderr, "DEBUG: Generating %d random peers on random torrents. This may take a while. (Setting RANDOMTORRENTS in trackerlogic.h)\n", RANDOMTORRENTS);
  trackerlogic_add_random_torrents(RANDOMTORRENTS);
  fprintf(stderr, "... done.\n");
#endif

  if (g_statefile)
    load_state(g_statefile);
  udp_init();
  state_load();

  /* Nothing that adds a peer runs before the state file has been read */
  livesync_init();
  listen_start_workers(FLAG_TCP, tcp_worker_install);
  listen_start_workers(FLAG_UDP, udp_worker_install);
#ifdef WANT_XDP
  xdp_start();
#endif

  server_mainloop(0);
#ifdef WANT_XDP
  xdp_stop();
#endif
  worker_stop_all();
  livesync_deinit();
  state_save();

  /* No thread is serving any more, so the teardown can run where a debugger
     and the sanitizers can follow it */
  trackerlogic_deinit();
#ifdef WANT_XDP
  xdp_close();
#endif
#ifdef WANT_SYSLOGS
  closelog();
#endif

  event_deinit();
  fdstate_deinit();
  return 0;
}
