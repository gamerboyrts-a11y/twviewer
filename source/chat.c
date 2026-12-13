#include "chat.h"
#include "chat_ca.h"
#include "worker.h"
#include "transfer.h"
#include <stdio.h>
#include <string.h>

typedef enum { CHAT_IDLE, CHAT_CONNECTING, CHAT_REGISTERING, CHAT_JOINING, CHAT_JOINED, CHAT_REJECTED } ChatState;

static struct {
    /* The worker owns both handles from threadCreate until join_worker.
     * It never sees the UI or account data. */
    Thread thread;
    atomic_bool active, done;
    CURL *easy;
    CURLM *multi;
    CURLcode result;

    ChatState state;
    u64 retry_at, deadline, write_deadline;
    char channel[49], nick[32], status[56];
    bool logged_in;
    char rx[2048], tx[512], echo[128];
    size_t used, sent, pending;
    bool discard;
} chat;

static CURLcode chat_connect(void) {
    if (!chat.active) return CURLE_ABORTED_BY_CALLBACK;
    CURL *c = chat.easy = curl_easy_init();
    if (!c) return CURLE_OUT_OF_MEMORY;
    struct curl_blob root = { (void *)chat_ca, sizeof(chat_ca) - 1, CURL_BLOB_NOCOPY };
    /* TLS only, no HTTP request. Keep the multi handle attached for IRC. */
    if (curl_easy_setopt(c, CURLOPT_URL, "https://irc.chat.twitch.tv:6697/") ||
        curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L) ||
        curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &root) ||
        curl_easy_setopt(c, CURLOPT_PROXY, "") ||
        curl_easy_setopt(c, CURLOPT_IPRESOLVE, (long)CURL_IPRESOLVE_V4) ||
        curl_easy_setopt(c, CURLOPT_SSL_ENABLE_ALPN, 0L) ||
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L) ||
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L) ||
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L))
        return CURLE_FAILED_INIT;
    return transfer_perform(&chat.multi, c, &chat.active, true);
}

static void chat_connector(void *unused) {
    (void)unused;
    chat.result = chat_connect();
    chat.done = true;
}

void chat_request_stop(void) {
    chat.active = false;
}

void chat_stop(void) {
    chat_request_stop();
    join_worker(&chat.thread);
    if (chat.easy && chat.multi && chat.result == CURLE_OK)
        curl_multi_remove_handle(chat.multi, chat.easy);
    if (chat.easy) curl_easy_cleanup(chat.easy);
    if (chat.multi) curl_multi_cleanup(chat.multi);
    chat.easy = NULL;
    chat.multi = NULL;
    chat.state = CHAT_IDLE;
    chat.used = chat.sent = chat.pending = 0;
    chat.logged_in = chat.discard = false;
    chat.retry_at = 0;
    chat.status[0] = chat.echo[0] = 0;
    memset(chat.tx, 0, sizeof(chat.tx));
}

const char *chat_status(void) {
    return chat.status;
}

static void retry(const char *reason, int code) {
    chat_stop();
    if (code)
        snprintf(chat.status, sizeof(chat.status), "%s (%d). Retrying...", reason, code);
    else
        snprintf(chat.status, sizeof(chat.status), "%s. Retrying...", reason);
    chat.retry_at = svcGetSystemTick() + 5ULL * SYSCLOCK_ARM11;
}

static void rejected(const char *reason) {
    chat_stop();
    chat.state = CHAT_REJECTED;
    snprintf(chat.status, sizeof(chat.status), "%s", reason);
}

/* Keep a short write intact for the next tick, including TLS WANT_WRITE.
 * Never carry outgoing bytes across a disconnect or channel change. */
static bool flush_pending(void) {
    if (!chat.pending) return true;
    if (svcGetSystemTick() >= chat.write_deadline) {
        retry("Chat write timed out", 0);
        return false;
    }
    size_t written = 0;
    CURLcode rc = curl_easy_send(chat.easy, chat.tx + chat.sent,
                                 chat.pending - chat.sent, &written);
    if (rc == CURLE_AGAIN) return true;
    if (rc != CURLE_OK || !written) {
        retry("Chat write failed", rc);
        return false;
    }
    chat.sent += written;
    if (chat.sent == chat.pending) {
        memset(chat.tx, 0, chat.pending);
        chat.pending = chat.sent = 0;
        if (chat.echo[0]) {
            chat_push(chat.nick, chat.echo);
            chat.echo[0] = 0;
        }
    }
    return true;
}

static bool queue_command(const char *prefix, const char *arg) {
    if (strpbrk(arg, "\r\n")) return false;
    size_t space = sizeof(chat.tx) - chat.pending;
    int n = snprintf(chat.tx + chat.pending, space, "%s%s\r\n", prefix, arg);
    if (n <= 0 || (size_t)n >= space) return false;
    if (!chat.pending) chat.write_deadline = svcGetSystemTick() + 10ULL * SYSCLOCK_ARM11;
    chat.pending += n;
    return true;
}

bool chat_send(const char *text) {
    if (chat.state != CHAT_JOINED) return false;
    if (!chat.logged_in) {
        chat_push("System", "Log in to send messages");
        return false;
    }
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "PRIVMSG %s :", chat.channel);
    if (!*text || chat.pending || strlen(text) >= sizeof(chat.echo) ||
        !queue_command(prefix, text)) return false;
    strcpy(chat.echo, text);
    return flush_pending();
}

static bool login_name(char *dst, size_t capacity, const char *src) {
    size_t i = 0;
    for (; src[i]; ++i) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (i + 1 >= capacity ||
            !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
        dst[i] = c;
    }
    dst[i] = 0;
    return i > 0;
}

static char *word(char **cursor) {
    char *start = *cursor;
    char *p = start + strcspn(start, " ");
    if (*p) *p++ = 0;
    *cursor = p + strspn(p, " ");
    return start;
}

static void confirm_join(void) {
    if (chat.state != CHAT_JOINING) return;
    chat.state = CHAT_JOINED;
    chat.status[0] = 0;
    chat_push("System", "Joined channel!");
}

/* Parse the command before looking at its arguments. A user's message
 * containing PING, RECONNECT or NOTICE is still an ordinary message. */
static void handle_line(char *line) {
    if (*line == '@') word(&line);
    char *from = *line == ':' ? word(&line) + 1 : NULL;
    char *cmd = word(&line);
    if (!strcmp(cmd, "PING")) {
        if (!queue_command("PONG ", line)) retry("Chat ping failed", 0);
    } else if (!strcmp(cmd, "RECONNECT") || !strcmp(cmd, "ERROR")) {
        retry("Chat disconnected", 0);
    } else if (!strcmp(cmd, "NOTICE")) {
        if (chat.state == CHAT_REGISTERING && chat.logged_in &&
            (strstr(line, "authentication failed") || strstr(line, "Invalid NICK") ||
             strstr(line, "Improperly formatted auth"))) {
            rejected("Chat login failed. Sign in again.");
        } else if (chat.state != CHAT_JOINED) {
            retry("Chat join refused", 0);
        } else {
            char *msg = strstr(line, " :");
            if (msg) chat_push("System", msg + 2);
        }
    } else if (chat.state == CHAT_REGISTERING && !strcmp(cmd, "001")) {
        if (!queue_command("JOIN ", chat.channel)) {
            retry("Chat join failed", 0);
            return;
        }
        chat.state = CHAT_JOINING;
        strcpy(chat.status, "Joining chat...");
    } else if (chat.state == CHAT_JOINING || chat.state == CHAT_JOINED) {
        if (!strcmp(cmd, "366")) word(&line); /* target nick precedes room */
        char *room = word(&line);
        if (*room == ':') room++;
        if (strcmp(room, chat.channel)) return;
        if (!strcmp(cmd, "JOIN") || !strcmp(cmd, "366") || !strcmp(cmd, "ROOMSTATE")) {
            confirm_join();
        } else if (!strcmp(cmd, "PRIVMSG") && from && *line == ':') {
            char *bang = strchr(from, '!');
            if (!bang || bang == from) return;
            *bang = 0;
            confirm_join();
            chat_push(from, line + 1);
        }
    }
}

static void receive_lines(void) {
    /* Limit socket and parsing work per frame even in a very busy channel. */
    char buf[512];
    for (int pass = 0; pass < 4; ++pass) {
        size_t n = 0;
        CURLcode rc = curl_easy_recv(chat.easy, buf, sizeof(buf), &n);
        if (rc == CURLE_AGAIN) break;
        if (rc != CURLE_OK || !n) {
            retry("Chat disconnected", rc);
            return;
        }
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                if (!chat.discard && chat.used) {
                    if (chat.rx[chat.used-1] == '\r') --chat.used;
                    chat.rx[chat.used] = 0;
                    handle_line(chat.rx);
                    if (!chat.easy) return;
                }
                chat.discard = false;
                chat.used = 0;
            } else if (!buf[i] || chat.used == sizeof(chat.rx) - 1) {
                chat.discard = true;
            } else if (!chat.discard) {
                chat.rx[chat.used++] = buf[i];
            }
        }
        if (chat.state == CHAT_JOINED)
            chat.deadline = svcGetSystemTick() + 6ULL * 60 * SYSCLOCK_ARM11;
        if (chat.pending || n < sizeof(buf)) break;
    }
}

void chat_tick(const char *channel, const char *nick, const char *pass, bool logged_in) {
    u64 now = svcGetSystemTick();
    if (chat.state == CHAT_REJECTED || now < chat.retry_at) return;
    if (chat.state == CHAT_IDLE) {
        chat.channel[0] = '#';
        if (!login_name(chat.channel + 1, sizeof(chat.channel) - 1,
                        *channel == '#' ? channel + 1 : channel)) {
            rejected("Check the channel name.");
            return;
        }
        if (!login_name(chat.nick, sizeof(chat.nick), nick)) {
            rejected("Check chat login in Settings.");
            return;
        }
        chat.logged_in = logged_in;
        chat.state = CHAT_CONNECTING;
        strcpy(chat.status, "Connecting to chat...");
        chat.active = true;
        chat.done = false;
        chat.thread = threadCreate(chat_connector, NULL, 64*1024, 0x30, 2, false);
        if (!chat.thread) retry("Chat worker unavailable", 0);
        return;
    }
    if (chat.state == CHAT_CONNECTING) {
        if (!chat.done) return;
        join_worker(&chat.thread);
        if (chat.result != CURLE_OK) {
            retry("Chat connection failed", chat.result);
            return;
        }
        if ((chat.logged_in && (strncmp(pass, "PASS oauth:", 11) || !pass[11] ||
                                !queue_command("", pass))) ||
            !queue_command("NICK ", chat.nick)) {
            rejected("Check chat login in Settings.");
            return;
        }
        chat.state = CHAT_REGISTERING;
        chat.deadline = now + 15ULL * SYSCLOCK_ARM11;
        strcpy(chat.status, "Waiting for Twitch chat...");
    }
    if (now >= chat.deadline) {
        retry(chat.state == CHAT_JOINING ? "Chat join timed out" : "Chat timed out", 0);
        return;
    }
    if (!flush_pending() || chat.pending) return;
    receive_lines();
    if (chat.pending) flush_pending();
}
