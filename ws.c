#include "ws.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define WS_HOST "127.0.0.1"
#define WS_PORT 49727

/* 0 = not in gameplay, 1 = in gameplay/ws failed */
volatile int ws_in_gameplay = 0;

static int ws_read(int fd, void *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = recv(fd, (char *)buf + got, len - got, 0);
    if (n <= 0)
      return -1;
    got += (size_t)n;
  }
  return 0;
}

static int ws_connect(void) {
  struct addrinfo hints, *ai;
  char port[16];
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  snprintf(port, sizeof(port), "%d", WS_PORT);
  if (getaddrinfo(WS_HOST, port, &hints, &ai) != 0)
    return -1;

  int fd = socket(ai->ai_family, ai->ai_socktype, 0);
  if (fd < 0 || connect(fd, ai->ai_addr, ai->ai_addrlen) < 0) {
    if (fd >= 0)
      close(fd);
    freeaddrinfo(ai);
    return -1;
  }
  freeaddrinfo(ai);

  const char *req = "GET / HTTP/1.1\r\n"
                    "Host: " WS_HOST ":49727\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                    "Sec-WebSocket-Version: 13\r\n\r\n";
  if (send(fd, req, strlen(req), 0) < 0) {
    close(fd);
    return -1;
  }

  char c;
  int st = 0;
  while (1) {
    if (recv(fd, &c, 1, 0) != 1) {
      close(fd);
      return -1;
    }
    if (c == '\r' && (st == 0 || st == 2))
      st = st == 0 ? 1 : 3;
    else if (c == '\n' && (st == 1 || st == 3)) {
      if (st == 3)
        break;
      st = 2;
    } else {
      st = 0;
    }
  }

  return fd;
}

static int ws_message_gameplay(const char *buf) {
  if (!strstr(buf, "UserActivityWebSocketMessage"))
    return -1;
  return strstr(buf, "InSoloGame") || strstr(buf, "InMultiplayerGame");
}

void *ws_thread(void *arg) {
  (void)arg;
  int fd = ws_connect();
  if (fd < 0) {
    ws_in_gameplay = 1;
    return NULL;
  }

  char frame_buf[65536];
  while (1) {
    unsigned char hdr[2];
    if (ws_read(fd, hdr, 2) < 0)
      break;
    int op = hdr[0] & 0x0F;
    int masked = (hdr[1] & 0x80) != 0;
    uint64_t plen = hdr[1] & 0x7F;
    if (plen == 126) {
      unsigned char ext[2];
      if (ws_read(fd, ext, 2) < 0)
        break;
      plen = ntohs(*(unsigned short *)ext);
    } else if (plen == 127) {
      unsigned char ext[8];
      if (ws_read(fd, ext, 8) < 0)
        break;
      plen = 0;
      for (int i = 0; i < 8; i++)
        plen = (plen << 8) | ext[i];
    }
    unsigned char mask[4] = {0};
    if (masked && ws_read(fd, mask, 4) < 0)
      break;
    if (plen >= sizeof(frame_buf)) {
      char *tmp = malloc(plen);
      if (!tmp || ws_read(fd, tmp, plen) < 0) {
        free(tmp);
        break;
      }
      free(tmp);
      continue;
    }
    if (ws_read(fd, frame_buf, plen) < 0)
      break;
    if (masked)
      for (uint64_t i = 0; i < plen; i++)
        frame_buf[i] ^= mask[i % 4];

    if (op == 0x8)
      break;
    if (op == 0x9)
      continue;
    if (op != 0x1)
      continue;

    frame_buf[plen] = '\0';
    int g = ws_message_gameplay(frame_buf);
    if (g >= 0)
      ws_in_gameplay = g;
  }

  close(fd);
  return NULL;
}
