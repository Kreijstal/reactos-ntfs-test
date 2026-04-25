CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
ROOT = ../..
LIBNTOS = $(ROOT)/libntos-user/libntos-user.a
CPPFLAGS += -I$(ROOT)/libntos-user/include
LDFLAGS += -rdynamic
LDLIBS += -Wl,--whole-archive $(LIBNTOS) -Wl,--no-whole-archive -pthread -ldl

TARGET = ntos_pe_loader

.PHONY: all clean

all: $(TARGET)

$(TARGET): ntos_pe_loader.c $(LIBNTOS) $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

clean:
	rm -f $(TARGET)
