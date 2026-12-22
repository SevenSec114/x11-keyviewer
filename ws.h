#ifndef WS_H
#define WS_H

extern volatile int ws_in_gameplay;

void *ws_thread(void *arg);

#endif
