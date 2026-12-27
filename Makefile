SOURCES = kobo-emu.c ink.c speed.c sound.c

kobo-emu: $(SOURCES) ink.h ink_model.h speed.h sound.h
	$(CC) -O2 -Wall -Wextra -o $@ $(SOURCES) $(shell pkg-config --cflags --libs sdl3 zlib) -lm -lpthread

clean:
	rm -f kobo-emu

.PHONY: clean
