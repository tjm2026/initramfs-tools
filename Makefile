CFLAGS += -Wall -Wextra -O2

all: copy_file unmkinitramfs
clean:
	rm -f copy_file unmkinitramfs

.PHONY: all clean
