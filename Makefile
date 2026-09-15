CC = gcc
#CFLAGS = -Wall -Wextra -std=c11 -O2 -pthread
CFLAGS = -Wall -Wextra -std=c11 -O3 -march=native -flto -funroll-loops -fomit-frame-pointer

TARGET = ring_buf_test.out
PING = ring_buf_ping_pong.out
MINLAT = count_minimal_latency.out
NAIVE = ring_buf_test_naive.out
SCAN = bench_scan.out
RTEST = ring_router_test.out
LIBNAME = nictus.a
ARCHIVE = lib$(LIBNAME)
LIBS=-pthread -lm
SRCS = ring_buf_test_int.c
OBJS = $(SRCS:.c=.o)
RING_BUF_OBJ = ring_buf.o
ROUTER_OBJ = ring_router.o

all: $(ARCHIVE) $(TARGET) $(PING) $(MINLAT) $(NAIVE) $(SCAN) $(RTEST)

# Step 1: Compile ring_buf.c into an object file
$(RING_BUF_OBJ): ring_buf.c ring_buf.h
	$(CC) $(CFLAGS) -c ring_buf.c -o $(RING_BUF_OBJ)

$(ROUTER_OBJ): ring_router.c ring_router.h ring_buf.h
	$(CC) $(CFLAGS) -c ring_router.c -o $(ROUTER_OBJ)

# Step 2: Create the static library (.a)
$(ARCHIVE): $(RING_BUF_OBJ) $(ROUTER_OBJ)
	ar rcs $(ARCHIVE) $(RING_BUF_OBJ) $(ROUTER_OBJ)

# Step 3: Compile and link the test program with the static library
$(TARGET): $(OBJS) $(ARCHIVE)
	$(CC) $(CFLAGS) -o $(TARGET) $(OBJS) $(ARCHIVE) $(LIBS)

# Ping-pong latency test
$(PING): ring_buf_ping_pong.o $(ARCHIVE)
	$(CC) $(CFLAGS) -o $(PING) ring_buf_ping_pong.o $(ARCHIVE) $(LIBS)

# Raw one-way latency floor probe (no ring buffer, no synchronization)
$(MINLAT): count_minimal_latency.c
	$(CC) $(CFLAGS) -o $(MINLAT) count_minimal_latency.c $(LIBS)

# Naive mutex reference: the SAME test program linked against a textbook
# ring buffer (one mutex per message) instead of the lock-free library
$(NAIVE): $(OBJS) rb_naive.c ring_buf.h
	$(CC) $(CFLAGS) -o $(NAIVE) $(OBJS) rb_naive.c $(LIBS)

# Column-scan constants for the router (empty-probe / occupancy-1 sweep)
$(SCAN): bench_scan.o $(ARCHIVE)
	$(CC) $(CFLAGS) -o $(SCAN) bench_scan.o $(ARCHIVE) $(LIBS)

# Router functional test (contracts, per-pair FIFO, concurrent 2x2)
$(RTEST): ring_router_test.o $(ARCHIVE)
	$(CC) $(CFLAGS) -o $(RTEST) ring_router_test.o $(ARCHIVE) $(LIBS)

# Header prerequisites for objects built by the generic %.o rule
ring_router_test.o: ring_router.h ring_buf.h
bench_scan.o: ring_buf.h

# Rule for compiling object files
%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# Clean up generated files: every binary artifact, incl. ones built by
# Makefile-afl / Makefile-afl-router and the bench scripts. CSV/report
# files are measurement data — never removed here.
clean:
	rm -f *.o *.a *.out bench_build/*.out
