CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c11 -Wno-format-truncation
SDL_CFLAGS := $(shell sdl2-config --cflags 2>/dev/null)
SDL_LIBS := $(shell sdl2-config --libs 2>/dev/null)
ifeq ($(SDL_LIBS),)
  SDL_CFLAGS := -DCUBE_NO_SDL
endif

cube: cube.c util.c util.h brief.h font.h
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ cube.c util.c $(SDL_LIBS) -lz -lm

# BRIEF.md is compiled in: `cube brief` prints it
brief.h: BRIEF.md
	awk 'BEGIN { print "static const char BRIEF_TEXT[] =" } { gsub(/\\/, "\\\\"); gsub(/"/, "\\\""); print "    \"" $$0 "\\n\"" } END { print "    \"\";" }' BRIEF.md > $@

clean:
	rm -f cube brief.h
.PHONY: clean
