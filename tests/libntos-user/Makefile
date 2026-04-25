CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
ROOT = ../..
CPPFLAGS += -I$(ROOT)/libntos-user/include
LDFLAGS += -pthread
LDLIBS += $(ROOT)/libntos-user/libntos-user.a

TARGETS = test_libntos_user test_apc_stress

.PHONY: all clean run

all: $(TARGETS)

test_libntos_user: test_libntos_user.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

test_apc_stress: test_apc_stress.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

run: $(TARGETS)
	./test_libntos_user
	./test_apc_stress

clean:
	rm -f $(TARGETS)
