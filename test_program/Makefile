CC = x86_64-w64-mingw32-gcc
CFLAGS = -O2 -Wall -static
TARGET = ntfs_test.exe

all: $(TARGET)

$(TARGET): ntfs_test.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(TARGET)

.PHONY: all clean
