build:
	@mkdir -p out
	@cc -O2 -Wall keyviewer.c ws.c -o out/keyviewer -lX11 -lXrender -lXext -lpthread

osu: build
	@./out/keyviewer z c x

clean:
	@rm -rf out

.PHONY: build osu clean
