CC      = cc
CFLAGS  = -O2 -Wall
LDFLAGS = -lX11 -lXrender -lXext -lpthread

build:
	@$(CC) $(CFLAGS) keyviewer.c -o keyviewer $(LDFLAGS)

osu: build
	@./keyviewer z c x

clean:
	@rm -f keyviewer

.PHONY: build osu clean
