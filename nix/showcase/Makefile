# glass-showcase: main.c + LVGL (expects the LVGL source tree in ./lvgl).
CC ?= cc
CFLAGS ?= -O2
CFLAGS += -I. -DLV_CONF_INCLUDE_SIMPLE -Wall
# Any TrueType font with Latin-1 (the Nix build uses Montserrat Medium).
FONT ?= font.ttf
LVGL_SRC := $(shell find lvgl/src -name '*.c')
OBJ := main.o font.o $(LVGL_SRC:.c=.o)

glass-showcase: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) -lm

font.o: font.S $(FONT)
	$(CC) -c -DFONT_PATH='"$(FONT)"' -o $@ font.S

%.o: %.c lv_conf.h
	$(CC) $(CFLAGS) -c -o $@ $<

install: glass-showcase
	install -Dm755 glass-showcase $(DESTDIR)$(PREFIX)/bin/glass-showcase

clean:
	rm -f glass-showcase $(OBJ)
