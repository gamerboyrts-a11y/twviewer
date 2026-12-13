#pragma once
#include <stdbool.h>

/* The UI supplies the line sink. All calls except the TLS handshake run
 * on the main thread. Cancel before stopping video, then join in chat_stop. */
void chat_push(const char *nick, const char *text);
void chat_request_stop(void);
void chat_stop(void);
void chat_tick(const char *channel, const char *nick, const char *pass, bool logged_in);
const char *chat_status(void);
bool chat_send(const char *text);
