CC = gcc
CFLAGS = -std=gnu11 -O2 -Wall -Wextra -Wpedantic
GL_LIBS ?= -lGL -lglut -lm
TEAM = family.c counter.c view.c
SRC = main.c $(TEAM)

.PHONY: all run debug processes tree ipc clean
all: civil

civil: $(SRC) common.h
	$(CC) $(CFLAGS) $(SRC) -o $@ $(GL_LIBS)
run: civil
	./civil config.txt

civil-debug: $(SRC) common.h
	$(CC) $(CFLAGS) -g -DDEBUG $(SRC) -o $@ $(GL_LIBS)
debug: civil-debug
	./civil-debug config.txt

processes:
	ps -eo pid,ppid,comm,args | awk '$$3 == "civil" || $$3 == "viewer" || $$3 ~ /^desk_[0-9]+$$/'
tree:
	@for p in $$(pgrep -x civil); do pstree -p $$p; done
ipc:
	ipcs -q; ipcs -m; ipcs -s
clean:
	rm -f civil civil-debug *.o
