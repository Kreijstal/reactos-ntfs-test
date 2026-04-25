CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
ROOT = ../..
CPPFLAGS += -I$(ROOT)/libntos-user/include
LDFLAGS += -pthread
LDLIBS += $(ROOT)/libntos-user/libntos-user.a

# A separate libntos-user variant compiled at NTOS_USER_NTDDI_VERSION ==
# WIN8 so test_suspend_stress_win8 exercises the WIN8+ KTHREAD layout
# (KEVENT SuspendEvent / SchedulerApc) end-to-end. The two .a archives
# live next to each other; they're ABI-incompatible by construction
# (that's the whole point), and that's fine because each test binary
# links exactly one of them.
WIN8_LIB = $(ROOT)/libntos-user/libntos-user-win8.a
WIN8_OBJDIR = $(ROOT)/libntos-user/.win8-objs
WIN8_SRCS = \
	$(ROOT)/libntos-user/ex/pool.c \
	$(ROOT)/libntos-user/ke/event.c \
	$(ROOT)/libntos-user/ke/irql.c \
	$(ROOT)/libntos-user/ke/spinlock.c \
	$(ROOT)/libntos-user/ke/thread.c \
	$(ROOT)/libntos-user/ke/apc.c \
	$(ROOT)/libntos-user/ke/wait.c \
	$(ROOT)/libntos-user/ke/callout.c \
	$(ROOT)/libntos-user/io/device.c \
	$(ROOT)/libntos-user/io/irp.c
WIN8_OBJS = $(patsubst $(ROOT)/libntos-user/%.c,$(WIN8_OBJDIR)/%.o,$(WIN8_SRCS))

TARGETS = test_libntos_user test_apc_stress test_suspend_stress test_suspend_stress_win8 \
          test_wait_stress test_wait_stress_win8 \
          test_callout_stress test_callout_stress_win8

.PHONY: all clean run

all: $(TARGETS)

test_libntos_user: test_libntos_user.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

test_apc_stress: test_apc_stress.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

test_suspend_stress: test_suspend_stress.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

# WIN8 variant: same source, defined NTOS_USER_NTDDI_VERSION=0x06020000.
test_suspend_stress_win8: test_suspend_stress.c $(WIN8_LIB) $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -DNTOS_USER_NTDDI_VERSION=0x06020000 -o $@ $< $(WIN8_LIB) $(LDFLAGS)

test_wait_stress: test_wait_stress.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

test_wait_stress_win8: test_wait_stress.c $(WIN8_LIB) $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -DNTOS_USER_NTDDI_VERSION=0x06020000 -o $@ $< $(WIN8_LIB) $(LDFLAGS)

test_callout_stress: test_callout_stress.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

test_callout_stress_win8: test_callout_stress.c $(WIN8_LIB) $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -DNTOS_USER_NTDDI_VERSION=0x06020000 -o $@ $< $(WIN8_LIB) $(LDFLAGS)

$(WIN8_LIB): $(WIN8_OBJS)
	$(AR) rcs $@ $^

$(WIN8_OBJDIR)/%.o: $(ROOT)/libntos-user/%.c $(ROOT)/libntos-user/include/ntos_user.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) -DNTOS_USER_NTDDI_VERSION=0x06020000 -c -o $@ $<

run: $(TARGETS)
	./test_libntos_user
	./test_apc_stress
	./test_suspend_stress
	./test_suspend_stress_win8
	./test_wait_stress
	./test_wait_stress_win8
	./test_callout_stress
	./test_callout_stress_win8

clean:
	rm -f $(TARGETS)
	rm -f $(WIN8_LIB)
	rm -rf $(WIN8_OBJDIR)
