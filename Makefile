CC ?= gcc
AR ?= ar

.PHONY: all libntos-user ntos-pe-loader test-libntos-user clean

all: libntos-user

libntos-user:
	$(MAKE) -C libntos-user

ntos-pe-loader: libntos-user
	$(MAKE) -C tools/pe-loader

test-libntos-user: libntos-user
	$(MAKE) -C tests/libntos-user
	./tests/libntos-user/test_libntos_user

clean:
	$(MAKE) -C libntos-user clean
	$(MAKE) -C tests/libntos-user clean
	$(MAKE) -C tools/pe-loader clean
