/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever.

   $id$ */

/* System */
#include <string.h>

/* Opentracker */
#include "test.h"

struct module {
  const char *name;
  void (*run)(void);
};

static const struct module modules[] = {{"ot_urlencoded", test_urlencoded},
                                        {"ot_iovec", test_iovec},
                                        {"ot_vector", test_vector},
                                        {"ot_random", test_random},
                                        {"ot_hex", test_hex},
                                        {"ot_scan", test_scan},
                                        {"ot_buf", test_buf},
                                        {"ot_ip", test_ip},
                                        {"ot_socket", test_socket},
                                        {"ot_mutex", test_mutex},
                                        {"ot_batch", test_batch},
                                        {"ot_fdstate", test_fdstate},
                                        {"ot_event", test_event},
                                        {"ot_fmt", test_fmt},
                                        {"ot_accesslist", test_accesslist},
                                        {NULL, NULL}};

/* Run every module, or only those whose name contains argv[1] */
int main(int argc, char **argv) {
  const struct module *m;

  for (m = modules; m->name; ++m) {
    if (argc > 1 && !strstr(m->name, argv[1]))
      continue;
    test_module(m->name);
    m->run();
  }

  return test_summary();
}
