CC      = cc
CFLAGS  = -O2 -Wall
LDFLAGS = -lX11 -lXrender -lXext -lpthread

build:
	@mkdir -p out
	@$(CC) $(CFLAGS) keyviewer.c ws.c -o out/keyviewer $(LDFLAGS)

osu: build
	@./out/keyviewer z c x

clean:
	@rm -rf out

.PHONY: build osu clean
