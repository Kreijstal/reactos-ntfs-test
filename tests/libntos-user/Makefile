CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
ROOT = ../..
CPPFLAGS += -I$(ROOT)/libntos-user/include
LDFLAGS += -pthread
LDLIBS += $(ROOT)/libntos-user/libntos-user.a

TARGET = test_libntos_user

.PHONY: all clean

all: $(TARGET)

$(TARGET): test_libntos_user.c $(ROOT)/libntos-user/libntos-user.a $(ROOT)/libntos-user/include/ntos_user.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS) $(LDFLAGS)

clean:
	rm -f $(TARGET)
