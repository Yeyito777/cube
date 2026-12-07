CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c11 -Wno-format-truncation
SDL_CFLAGS := $(shell sdl2-config --cflags 2>/dev/null)
SDL_LIBS := $(shell sdl2-config --libs 2>/dev/null)
ifeq ($(SDL_LIBS),)
  SDL_CFLAGS := -DCUBE_NO_SDL
endif

cube: cube.c entity.c util.c util.h brief.h font.h entitydump.h
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ cube.c util.c $(SDL_LIBS) -lz -lm

# BRIEF.md is compiled in: `cube brief` prints it
brief.h: BRIEF.md
	awk 'BEGIN { print "static const char BRIEF_TEXT[] =" } { gsub(/\\/, "\\\\"); gsub(/"/, "\\\""); print "    \"" $$0 "\\n\"" } END { print "    \"\";" }' BRIEF.md > $@

# EntityDump.java is compiled in: `cube assets fetch` runs it with java to dump vanilla entity models
entitydump.h: EntityDump.java
	awk 'BEGIN { print "static const char ENTITYDUMP_JAVA[] =" } { gsub(/\\/, "\\\\"); gsub(/"/, "\\\""); print "    \"" $$0 "\\n\"" } END { print "    \"\";" }' EntityDump.java > $@

clean:
	rm -f cube brief.h entitydump.h
.PHONY: clean
