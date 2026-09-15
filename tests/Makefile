# Builds the functional test binaries against the library source directly
# (each in both variants: line format and -DRB_INT_INDEXED).
# Tests that need other flags (sanitizers, RB_WAIT_SPIN, mutants) rebuild
# ring_buf.c themselves inside their NN-*.sh scripts.

CC      = gcc
CFLAGS  = -Wall -Wextra -std=c11 -O3 -march=native -flto -funroll-loops -fomit-frame-pointer
LIBS    = -pthread
B       = build
RB      = ../ring_buf.c
TESTS   = 01-func-single 02-func-burst 03-func-wait 06-tsan-modes

BINS    = $(patsubst %,$(B)/%-line,$(TESTS)) $(patsubst %,$(B)/%-idx,$(TESTS))

all: $(BINS)

$(B):
	mkdir -p $(B)

$(B)/%-line: %.c $(RB) ../ring_buf.h | $(B)
	$(CC) $(CFLAGS) -I.. -o $@ $< $(RB) $(LIBS)

$(B)/%-idx: %.c $(RB) ../ring_buf.h | $(B)
	$(CC) $(CFLAGS) -DRB_INT_INDEXED -I.. -o $@ $< $(RB) $(LIBS)

# Router test binaries: additionally link ../ring_router.c (explicit rules
# take precedence over the patterns above)
RTR     = ../ring_router.c
RTESTS  = 17-router-func 18-router-tsan-modes
RBINS   = $(patsubst %,$(B)/%-line,$(RTESTS)) $(patsubst %,$(B)/%-idx,$(RTESTS))

all: $(RBINS)

$(B)/17-router-func-line: 17-router-func.c $(RTR) $(RB) ../ring_router.h ../ring_buf.h | $(B)
	$(CC) $(CFLAGS) -I.. -o $@ $< $(RTR) $(RB) $(LIBS)

$(B)/17-router-func-idx: 17-router-func.c $(RTR) $(RB) ../ring_router.h ../ring_buf.h | $(B)
	$(CC) $(CFLAGS) -DRB_INT_INDEXED -I.. -o $@ $< $(RTR) $(RB) $(LIBS)

$(B)/18-router-tsan-modes-line: 18-router-tsan-modes.c $(RTR) $(RB) ../ring_router.h ../ring_buf.h | $(B)
	$(CC) $(CFLAGS) -I.. -o $@ $< $(RTR) $(RB) $(LIBS)

$(B)/18-router-tsan-modes-idx: 18-router-tsan-modes.c $(RTR) $(RB) ../ring_router.h ../ring_buf.h | $(B)
	$(CC) $(CFLAGS) -DRB_INT_INDEXED -I.. -o $@ $< $(RTR) $(RB) $(LIBS)

clean:
	rm -rf $(B) logs

.PHONY: all clean
