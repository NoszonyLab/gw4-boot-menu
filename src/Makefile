CC = aarch64-linux-gnu-gcc
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -ffunction-sections -fdata-sections
LDFLAGS = -static -s -Wl,--gc-sections -Wl,--build-id=none
SRC = init.c menu.c setting.c state.c supervise.c
OUT = ../out/bootmenu

$(OUT): $(SRC) $(wildcard *.h) Makefile
	mkdir -p $(dir $(OUT))
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -o $@ $(SRC)
