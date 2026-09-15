#!/bin/bash

# Router counterpart of afl_run.sh: same governor tweak, then afl-fuzz on
# the persistent-mode router harness (unbounded; Ctrl-C to stop).
sudo su root -c 'cd /sys/devices/system/cpu ;  echo performance | tee cpu*/cpufreq/scaling_governor ; echo "-1" /proc/sys/kernel/perf_event_paranoid'
AFL_MAP_SIZE=10000000 afl-fuzz -i ./afl_input_router -m 1000 -o ./afl_output_router ./ring_router_afl.out
