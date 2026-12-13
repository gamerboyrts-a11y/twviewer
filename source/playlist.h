#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

typedef struct {
    char uri[4096];
    uint64_t sequence;
    bool numbered;
} PlaylistCursor;

typedef struct {
    const char *uri, *map;  /* borrow strings from the mutable playlist */
    uint64_t sequence;
    bool numbered, discontinuity, playable;
} PlaylistEntry;

typedef enum { PLAYLIST_IDLE, PLAYLIST_FILTERED, PLAYLIST_READY } PlaylistResult;

/* Stay within the STREAM-INF line. Some playlists omit CODECS, in which
 * case the decoder will still verify the bitstream before sending it to MVD. */
static inline bool playlist_avc(const char *line, const char *end) {
    const char *p = strstr(line, "CODECS=");
    if (!p || p >= end) return true;
    p += 7;
    bool quoted = p < end && *p == '"';
    if (quoted) p++;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (end - p >= 4 && (!strncmp(p, "avc1", 4) || !strncmp(p, "avc3", 4)) &&
            (end - p == 4 || p[4] == '.' || p[4] == ',' || p[4] == '"')) return true;
        while (p < end && *p != ',' && *p != '"') p++;
        if (!quoted || p == end || *p != ',') break;
        p++;
    }
    return false;
}

/* Prefer a known rate up to 30 FPS when dimensions match. The CODECS
 * attribute is optional and is checked separately by playlist_avc. */
static inline bool playlist_standard_rate(const char *line, const char *end) {
    const char *p = strstr(line, "FRAME-RATE=");
    if (!p || p >= end || (p != line && p[-1] != ',' && p[-1] != ':')) return false;
    p += 11;
    if (p >= end || *p < '0' || *p > '9') return false;
    unsigned rate = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        rate = rate * 10 + (*p++ - '0');
        if (rate > 30) return false;
    }
    if (!rate) return false;
    if (p < end && *p == '.') {
        ++p;
        if (p == end || *p < '0' || *p > '9') return false;
        while (p < end && *p >= '0' && *p <= '9') {
            if (rate == 30 && *p != '0') return false;
            ++p;
        }
    }
    return p == end || *p == ',' || *p == '\r';
}

/* Some playlists append comma-separated fields to the exact live title. */
static bool playlist_live(const char *line) {
    const char *p = strchr(line, ',');
    if (!p) return false;
    do { p++; } while (*p == ' ' || *p == '\t');
    if (strncmp(p, "live", 4)) return false;
    p += 4;
    while (*p == ' ' || *p == '\t') p++;
    return *p == 0 || *p == ',';
}

/* Advance only after a complete download enters the queue. Sequence numbers
 * include filtered segments. A sliding window keeps stack usage bounded. */
static PlaylistResult playlist_pick(char *body, bool adfree,
                                    const PlaylistCursor *last, PlaylistEntry *out) {
    enum { WINDOW = 32 };
    PlaylistEntry window[WINDOW];
    size_t count = 0;
    uint64_t sequence = 0;
    bool numbered = false, pending = false, playable = false, gap = false;
    const char *map = NULL;
    for (char *line = body; *line; ) {
        char *next = line + strcspn(line, "\r\n");
        if (*next) *next++ = 0;
        if (!strncmp(line, "#EXT-X-MEDIA-SEQUENCE:", 22)) {
            char *end;
            sequence = strtoull(line + 22, &end, 10);
            numbered = end != line + 22 && !*end;
        } else if (!strncmp(line, "#EXT-X-MAP:", 11)) {
            char *uri = strstr(line + 11, "URI=\"");
            char *end = uri ? strchr(uri + 5, '"') : NULL;
            if (!end || end == uri + 5) return PLAYLIST_IDLE;
            *end = 0;
            map = uri + 5;
        } else if (!strcmp(line, "#EXT-X-DISCONTINUITY")) {
            gap = true;
        } else if (!strncmp(line, "#EXTINF:", 8)) {
            pending = true;
            playable = !adfree || playlist_live(line);
        } else if (pending && *line && *line != '#') {
            window[count++ % WINDOW] = (PlaylistEntry){
                line, map, sequence++, numbered, gap, playable
            };
            pending = gap = false;
        }
        line = next;
    }
    if (!count) return PLAYLIST_IDLE;
    size_t first = count > WINDOW ? count - WINDOW : 0;
    size_t pick = count;
    bool found = false;
    if (last->uri[0]) {
        for (size_t i = first; i < count; i++) {
            const PlaylistEntry *e = &window[i % WINDOW];
            bool match = last->numbered && e->numbered ?
                         e->sequence == last->sequence : !strcmp(e->uri, last->uri);
            if (match) { pick = i + 1; found = true; break; }
        }
        if (!found && last->numbered && numbered) {
            if (window[(count - 1) % WINDOW].sequence <= last->sequence)
                return PLAYLIST_IDLE;
            if (window[first % WINDOW].sequence == last->sequence + 1) {
                pick = first;
                found = true;
            }
        }
    }
    bool reset = !found && last->uri[0];
    if (!found) {
        /* Start one segment back, staying on the current side of a break. */
        pick = count - 1;
        if (pick > first && window[pick % WINDOW].playable &&
            !window[pick % WINDOW].discontinuity && window[(pick-1) % WINDOW].playable)
            pick--;
    }
    while (pick < count && !window[pick % WINDOW].playable) {
        reset = true;
        pick++;
    }
    if (pick == count)
        return adfree && !window[(count-1) % WINDOW].playable ?
               PLAYLIST_FILTERED : PLAYLIST_IDLE;
    *out = window[pick % WINDOW];
    out->discontinuity |= reset;
    return strlen(out->uri) < sizeof(last->uri) ? PLAYLIST_READY : PLAYLIST_IDLE;
}
