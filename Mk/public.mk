# A tracker to put on the public internet, and the dashboard that goes with it.
# Statistics are only answered to blessed addresses and full scrapes are not
# compiled in at all. The blacklist does nothing until access.blacklist names one,
# tools/ot-block edits it.
BUILDDEPS+=Mk/public.mk

GO?=go
FEATURES_public=-DWANT_RESTRICT_STATS -DWANT_ACCESSLIST_BLACK -DOT_BUCKET_COUNT_BITS=$(OT_BUCKET_BITS)

BINARIES+=opentracker-public ot-dashboard

public: opentracker-public dashboard

opentracker-public: $(SOURCES) $(HEADERS) $(BUILDDEPS)
	$(CC) -o $@ $(CFLAGS) $(CPPFLAGS) $(OT_CFLAGS) $(FEATURES_public) $(HARDENING) $(SOURCES) $(LDFLAGS) $(OT_LDFLAGS) $(LDLIBS) $(HARDENING_LD)

# go keeps track of what is up to date by itself
dashboard:
	cd dashboard && $(GO) build -o ../ot-dashboard .

# The public build and the dashboard, driven together over loopback
check-local: public $(BINARY)
	$(PYTHON) tests/dashboard.py
	$(PYTHON) tests/block.py
	$(PYTHON) tests/update.py
	$(PYTHON) tests/concurrency.py
	cd dashboard && $(GO) test ./... && $(GO) vet ./...

.PHONY: public dashboard check-local
