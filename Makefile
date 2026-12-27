kobo-emu: kobo-emu.c
	$(CC) -O2 -Wall -Wextra -o $@ $< $(shell pkg-config --cflags --libs sdl3) -lpthread

clean:
	rm -f kobo-emu

.PHONY: clean
