build:
	@mkdir -p out
	@cc -O2 -Wall keyviewer.c ws.c -o out/keyviewer -lX11 -lXrender -lXext -lpthread

osu: build
	@./out/keyviewer -c config/osu.conf

taiko: build
	@./out/keyviewer -c config/taiko.conf

clean:
	@rm -rf out

.PHONY: build osu clean
