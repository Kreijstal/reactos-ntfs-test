CC ?= gcc
AR ?= ar
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
CPPFLAGS += -Iinclude
LIB = libntos-user.a

SRCS = \
	ex/pool.c \
	ke/event.c \
	ke/irql.c \
	ke/spinlock.c \
	ke/thread.c \
	ke/apc.c \
	ke/wait.c \
	ke/callout.c \
	io/device.c \
	io/irp.c

OBJS = $(SRCS:.c=.o)
HEADERS = include/ntos_user.h include/ntddk.h include/ntifs.h

.PHONY: all clean

all: $(LIB)

$(LIB): $(OBJS)
	$(AR) rcs $@ $^

$(OBJS): $(HEADERS)

clean:
	rm -f $(OBJS) $(LIB)
