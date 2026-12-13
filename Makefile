# StuckStop for QNX 8.0 (x86_64). Load the SDP 8.0 environment first
# (qnxsdp-env.sh, or qnxsdp-env.bat on Windows: see build.cmd), then: make
CC      = qcc
VARIANT ?= gcc_ntox86_64
CFLAGS  = -V$(VARIANT) -O2 -Wall -Wextra -std=gnu11 -Iinclude
OUT     = build/x86_64
LIB     = src/libstuckstop.c
TASKS   = $(OUT)/pump_dosing $(OUT)/pump_alarm $(OUT)/pump_display

all: $(OUT)/stuckstop $(TASKS) $(OUT)/pump_launcher $(OUT)/runaway $(OUT)/pd_selftest $(OUT)/esb_lock_test

$(OUT)/stuckstop: src/stuckstop.c src/esb6300.c src/esb6300.h include/stuckstop.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ src/stuckstop.c src/esb6300.c -lpci

# one program, three safety processes: the role comes from the name
$(OUT)/pump_task: demo/pump_task.c $(LIB) include/stuckstop.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ demo/pump_task.c $(LIB) -lsocket

$(TASKS): $(OUT)/pump_task
	cp $< $@

$(OUT)/pump_launcher: demo/pump_launcher.c
	$(CC) $(CFLAGS) -o $@ demo/pump_launcher.c

$(OUT)/runaway: demo/runaway.c
	$(CC) $(CFLAGS) -o $@ demo/runaway.c

$(OUT)/pd_selftest: tests/pd_selftest.c $(LIB) include/stuckstop.h
	$(CC) $(CFLAGS) -o $@ tests/pd_selftest.c $(LIB)

$(OUT)/esb_lock_test: tests/esb_lock_test.c src/esb6300.c src/esb6300.h
	$(CC) $(CFLAGS) -o $@ tests/esb_lock_test.c src/esb6300.c -lpci

clean:
	rm -rf build

.PHONY: all clean
