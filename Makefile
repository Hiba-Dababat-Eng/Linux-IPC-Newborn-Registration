CC = gcc
CFLAGS = -std=gnu11 -O2 -Wall -Wextra -Wpedantic
GL_LIBS ?= -lGL -lglut -lm

SRC = main.c family.c counter.c view.c
CONFIG ?= config.txt

.PHONY: all run debug processes tree ipc clean

all: civil

civil: $(SRC) common.h Makefile
	$(CC) $(CFLAGS) $(SRC) -o civil $(GL_LIBS)

run: civil
	./civil $(CONFIG)

# Enable debugging symbols and semaphore statistics
civil-debug: $(SRC) common.h Makefile
	$(CC) $(CFLAGS) -g -DDEBUG $(SRC) -o civil-debug $(GL_LIBS)

debug: civil-debug
	./civil-debug $(CONFIG)

# Process and IPC monitoring
processes:
	ps -eo pid,ppid,comm,args | awk 'NR == 1 || $$3 == "civil" || $$3 == "viewer" || $$3 ~ /^desk_[0-9]+$$/'

tree:
	@for p in $$(pgrep -x civil); do pstree -p $$p; done

ipc:
	ipcs -q; ipcs -m; ipcs -s

clean:
	rm -f civil civil-debug *.o
