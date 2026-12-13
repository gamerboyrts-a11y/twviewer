#include "video.h"
#include "mvd_session.h"
#include "audio.h"
#include "compat.h"
#include "worker.h"
#include "transfer.h"
#include "playlist.h"
#include "h264.h"
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <3ds/services/mvd.h>
#include <curl/curl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <citro3d.h>


/* sizing */
#define OUT_W    400
#define OUT_H    240
#define TEX_W    1024
#define TEX_H    512
#define NAL_MAX  (256*1024)
#define INPUT_PAD 64  /* FFmpeg AV_INPUT_BUFFER_PADDING_SIZE */
#define PES_MAX  (512*1024)
#define APES_MAX (64*1024)
#define SEG_MAX  (4*1024*1024)

/* segment buffer pool: queue slots + 1 in-flight download.  Fixed pool
 * kills the per-segment malloc/realloc churn that fragmented the heap
 * and crashed repeated channel switches at 360p+. */
#define SEG_QUEUE_DEPTH 2
#define SEG_POOL_N (SEG_QUEUE_DEPTH + 1)


/* state */
static struct {
    atomic_bool active, overlay, waiting_live, buffering, media_ready, recovering;
    atomic_bool unsupported;
    LightEvent stop;
    Thread metadata;
    bool initialized, texture_allocated;
    bool   offline, has_frame, uploading, mvd_ok, tex_valid;
    Thread thread;               /* downloader */
    LightLock lock;
    u8    *outbuf;               /* MVD RGB565 output (linear, page aligned) */
    u8    *nalbuf;               /* NAL input (linear) */
    u8    *stgbuf;               /* restride staging (linear, TEX_W pitch) */
    C3D_Tex           tex;
    Tex3DS_SubTexture subtex;
    C2D_Image         img;
    MVDSTD_Config     cfg;
    AvcPicture staged_picture;   /* published with has_frame under lock */
    int  quality;                /* VideoQuality, constant while workers run */
    char channel[48];
    char oauth[128];
    char client_id[48];
    char hls_url[4096];
    char usher_resolve[64];
    /* stream metadata (guarded by lock) */
    char meta_title[128];
    char meta_game[64];
    int  meta_viewers;
    bool meta_dirty;
} V;


/* The hardware decoder still consumes every reference frame. Limit
 * only 360p presentation, preserving fractional timestamp differences.
 * A quarter-period margin absorbs rounded DTS. Reset excess credit after
 * long frames to avoid presenting a burst. */
static u64 s_pace_tick;
static u64 s_frame_ticks = SYSCLOCK_ARM11 / 30;
static u64 s_display_credit;
static bool s_first_picture;

static void reset_cadence(void) {
    s_first_picture = true;
    s_display_credit = 0;
}

static bool display_due(unsigned height) {
    if (height != 360 || !quality_360(V.quality)) return true;
    const u64 period = SYSCLOCK_ARM11 / 30;
    if (s_first_picture) {
        s_first_picture = false;
        s_display_credit = period / 4;
        return true;
    }
    s_display_credit += s_frame_ticks;
    if (s_display_credit < period) return false;
    s_display_credit -= period;
    if (s_display_credit >= period) s_display_credit = period / 4;
    return true;
}

/* bearer token helper — strips "PASS " / "oauth:" prefix */
static const char *bearer_token(void) {
    const char *t = V.oauth;
    if (strncmp(t, "PASS ", 5) == 0) t += 5;
    if (strncmp(t, "oauth:", 6) == 0) t += 6;
    return (t[0] && strcmp(t, "schmoopiie") != 0) ? t : NULL;
}

/* Shared only by the serial downloader requests. Metadata has a separate session. */
static CURLM *s_downloads;
static void video_wait(s64 ns) {
    if (V.active) LightEvent_WaitTimeout(&V.stop, ns);
}

static void mark_offline(void) {
    if (!V.active) return;
    LightLock_Lock(&V.lock);
    V.offline = true;
    LightLock_Unlock(&V.lock);
}

/* Let video_stop interrupt an in-flight HTTPS transfer. */
static int curl_abort_video(void *userdata, curl_off_t dltotal,
                            curl_off_t dlnow, curl_off_t ultotal,
                            curl_off_t ulnow) {
    (void)userdata; (void)dltotal; (void)dlnow;
    (void)ultotal; (void)ulnow;
    return V.active ? 0 : 1;
}


/* curl write callback (growable buffer, geometric growth) */
typedef struct { char *d; size_t len, cap; } Buf;
static size_t cb(void *p, size_t s, size_t n, void *u) {
    Buf *b = u;
    if (!V.active || (s && n > SIZE_MAX / s)) return 0;
    size_t in = s*n;
    if (in > 1024*1024 - b->len) return 0;
    if (b->len+in+1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        while (ncap < b->len+in+1) ncap *= 2;
        if (ncap > 1024*1024 + 1) ncap = 1024*1024 + 1;
        char *t = realloc(b->d, ncap);
        if (!t) return 0;
        b->d = t; b->cap = ncap;
    }
    memcpy(b->d+b->len, p, in); b->len += in; b->d[b->len] = 0;
    return in;
}


/* make relative URL absolute using a base URL */
static char *resolve_url(const char *url, const char *base_url) {
    if (!url || !url[0]) return NULL;
    if (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7))
        return strdup(url);
    const char *scheme = strstr(base_url, "://");
    if (!scheme) return NULL;
    const char *host = scheme + 3;
    const char *path = host + strcspn(host, "/?#");
    const char *end = path + strcspn(path, "?#");
    if (*url == '/') end = url[1] == '/' ? scheme + 1 : path;
    else while (end > path && end[-1] != '/') end--;
    size_t prefix = (size_t)(end - base_url);
    bool slash = end == path && *url != '/';
    size_t n = strlen(url);
    char *full = malloc(prefix + slash + n + 1);
    if (!full) return NULL;
    memcpy(full, base_url, prefix);
    if (slash) full[prefix++] = '/';
    memcpy(full + prefix, url, n + 1);
    return full;
}


/* Generic HTTPS GET.
 * Persistent handle: the TLS session + TCP connection stay alive between
 * playlist polls (a fresh handshake costs 0.5-1s on 3DS and caused the
 * per-segment stutter).  Downloader thread only. */
static CURL *s_curl_pl = NULL;
static char *http_get(const char *url, const char *auth_hdr) {
    if (!V.active) return NULL;
    if (!s_curl_pl) s_curl_pl = curl_easy_init();
    CURL *c = s_curl_pl;
    if (!c) return NULL;
    Buf b = {malloc(4096), 0, 4096};
    if (!b.d) return NULL;
    b.d[0] = 0;

    curl_easy_reset(c);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_abort_video);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, NULL);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);

    struct curl_slist *resolve_list = NULL;
    if (V.usher_resolve[0] && strstr(url, "usher.ttvnw.net")) {
        resolve_list = curl_slist_append(NULL, V.usher_resolve);
        curl_easy_setopt(c, CURLOPT_RESOLVE, resolve_list);
    }

    struct curl_slist *headers = NULL;
    if (auth_hdr)
        headers = curl_slist_append(headers, auth_hdr);
    if (strstr(url, "usher.ttvnw.net")) {
        char cid_hdr[80];
        snprintf(cid_hdr, sizeof(cid_hdr), "Client-ID: %s", V.client_id);
        headers = curl_slist_append(headers, cid_hdr);
    }
    if (headers) curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);

    CURLcode res = transfer_run(&s_downloads, c, &V.active);
    if (headers) curl_slist_free_all(headers);

    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (resolve_list) curl_slist_free_all(resolve_list);

    if (!transfer_ok(res, code, b.len)) {
        free(b.d); return NULL;
    }
    return b.d;
}


/* Fetch GQL playback token and build HLS URL */
static bool fetch_hls_url(void) {
    /* Determine playerType based on quality setting */
    const char *player_type = "site";
    if (V.quality == QUAL_360P_ADFREE) player_type = "embed";  /* Ad-free mode uses embed token */

    char body[512];
    snprintf(body, sizeof(body),
        "[{\"operationName\":\"PlaybackAccessToken\","
        "\"query\":\"query PlaybackAccessToken($login:String!,$playerType:String!)"
        "{streamPlaybackAccessToken(channelName:$login,"
        "params:{platform:\\\"web\\\",playerBackend:\\\"mediaplayer\\\","
        "playerType:$playerType}){value signature}}\","
        "\"variables\":{\"login\":\"%s\",\"playerType\":\"%s\"}}]",
        V.channel, player_type);

    CURL *c = curl_easy_init(); if (!c) return false;
    Buf buf = {malloc(8192), 0, 8192};
    if (!buf.d) { curl_easy_cleanup(c); return false; }
    buf.d[0] = 0;

    struct curl_slist *h = NULL;
    h = curl_slist_append(h, "Content-Type: application/json");
    char gql_cid_hdr[80];
    snprintf(gql_cid_hdr, sizeof(gql_cid_hdr), "Client-ID: %s", V.client_id);
    h = curl_slist_append(h, gql_cid_hdr);

    const char *tok = bearer_token();
    if (tok) {
        char ahdr[256];
        snprintf(ahdr, sizeof(ahdr), "Authorization: Bearer %.*s", (int)sizeof(V.oauth)-1, tok);
        h = curl_slist_append(h, ahdr);
    }

    curl_easy_setopt(c, CURLOPT_URL, "https://gql.twitch.tv/gql");
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_abort_video);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, NULL);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    CURLcode gql_res = transfer_run(&s_downloads, c, &V.active);
    long gql_code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &gql_code);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);

    if (!transfer_ok(gql_res, gql_code, buf.len) || !V.active) { free(buf.d); return false; }

    char sig[128] = {0}, token_raw[2048] = {0};

    const char *ps = strstr(buf.d, "\"signature\"");
    if (ps) {
        ps += 11;
        while (*ps==':'||*ps==' ') ps++;
        if (*ps=='"') {
            ps++;
            const char *e = strchr(ps, '"');
            if (e) {
                size_t l = (size_t)(e-ps);
                if (l >= sizeof(sig)) l = sizeof(sig)-1;
                strncpy(sig, ps, l); sig[l] = 0;
            }
        }
    }

    const char *pv = strstr(buf.d, "\"value\"");
    if (pv) {
        pv += 7;
        while (*pv==':'||*pv==' ') pv++;
        if (*pv=='"') {
            pv++;
            int i = 0;
            while (*pv && i < (int)sizeof(token_raw)-1) {
                if (*pv=='"' && (i==0 || *(pv-1)!='\\')) break;
                token_raw[i++] = *pv++;
            }
            token_raw[i] = 0;
        }
    }

    free(buf.d);

    if (!sig[0] || !token_raw[0]) {
        return false;
    }

    /* unescape \" and \\ inside the token JSON */
    char token_unesc[2048] = {0};
    {
        const char *src = token_raw;
        int di = 0;
        while (*src && di < (int)sizeof(token_unesc)-1) {
            if (*src == '\\' && (*(src+1) == '"' || *(src+1) == '\\')) {
                token_unesc[di++] = *(src+1); src += 2;
            } else {
                token_unesc[di++] = *src++;
            }
        }
        token_unesc[di] = 0;
    }

    /* URL-encode the token */
    CURL *ce = curl_easy_init();
    if (!ce) return false;
    char *etok = curl_easy_escape(ce, token_unesc, 0);
    if (!etok) { curl_easy_cleanup(ce); return false; }

    /* lowercase channel name */
    char lc[48];
    int o = 0;
    for (int i = 0; V.channel[i] && o < (int)sizeof(lc)-1; i++) {
        char ch = V.channel[i];
        if (ch == '#') continue;
        lc[o++] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
    }
    lc[o] = 0;

    int url_len = snprintf(V.hls_url, sizeof(V.hls_url),
        "https://usher.ttvnw.net/api/channel/hls/%s.m3u8"
        "?sig=%s&token=%s&allow_source=true&allow_spectre=true&fast_breadcrumbs=true%s",
        lc, sig, etok, quality_360(V.quality) ? "&playlist_include_framerate=true" : "");
    curl_free(etok);
    curl_easy_cleanup(ce);
    if (url_len < 0 || (size_t)url_len >= sizeof(V.hls_url)) return false;

    /* A same-channel quality switch may retain the previous DNS result.
     * A session refresh clears it before another attempt. */
    if (V.usher_resolve[0]) return V.active;
    /* pre-resolve usher (3DS DNS is flaky with curl) */
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (!V.active) return false;
    if (getaddrinfo("usher.ttvnw.net", NULL, &hints, &res) == 0 && res) {
        char ip[32] = {0};
        inet_ntop(AF_INET, &((struct sockaddr_in*)res->ai_addr)->sin_addr,
                  ip, sizeof(ip));
        freeaddrinfo(res);
        snprintf(V.usher_resolve, sizeof(V.usher_resolve),
                 "usher.ttvnw.net:443:%s", ip);
    } else {
        V.usher_resolve[0] = 0;
    }

    return true;
}


/* Copy a JSON string value (src points just after the opening quote) into
 * dst, un-escaping and replacing non-printable/non-ASCII bytes with '?'. */
static void json_copy_string(const char *src, char *dst, int dstsz) {
    int o = 0;
    while (*src && o < dstsz - 1) {
        if (*src == '"') break;
        char ch;
        if (*src == '\\' && src[1]) {
            src++;
            ch = *src++;
            if (ch == 'n' || ch == 't') ch = ' ';
            else if (ch == 'u') {
                for (int k = 0; k < 4 && *src; k++) src++;
                ch = '?';
            }
        } else {
            ch = *src++;
        }
        dst[o++] = ((unsigned char)ch >= 32 && (unsigned char)ch < 127) ? ch : '?';
    }
    dst[o] = 0;
}


/* Metadata never occupies the media connection or delays playlist polling. */
static void fetch_stream_meta(CURLM **session) {
    char lc[48];
    int o = 0;
    for (int i = 0; V.channel[i] && o < (int)sizeof(lc)-1; i++) {
        char ch = V.channel[i];
        if (ch == '#') continue;
        lc[o++] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
    }
    lc[o] = 0;

    char body[320];
    snprintf(body, sizeof(body),
        "{\"query\":\"query($login:String!){user(login:$login)"
        "{stream{title viewersCount game{displayName}}}}\","
        "\"variables\":{\"login\":\"%s\"}}", lc);

    CURL *c = curl_easy_init();
    if (!c) return;
    Buf buf = {malloc(4096), 0, 4096};
    if (!buf.d) { curl_easy_cleanup(c); return; }
    buf.d[0] = 0;

    struct curl_slist *h = NULL;
    h = curl_slist_append(h, "Content-Type: application/json");
    char cid[80];
    snprintf(cid, sizeof(cid), "Client-ID: %s", V.client_id);
    h = curl_slist_append(h, cid);

    curl_easy_setopt(c, CURLOPT_URL, "https://gql.twitch.tv/gql");
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_abort_video);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, NULL);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    CURLcode res = transfer_run(session, c, &V.active);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);

    if (res != CURLE_OK || code != 200) {
        free(buf.d);
        return;
    }

    char title[128] = {0}, game[64] = {0};
    int viewers = -1;
    const char *tp = strstr(buf.d, "\"title\":\"");
    if (tp) json_copy_string(tp + 9, title, sizeof(title));
    const char *vp = strstr(buf.d, "\"viewersCount\":");
    if (vp) viewers = atoi(vp + strlen("\"viewersCount\":"));
    const char *gp = strstr(buf.d, "\"displayName\":\"");
    if (gp) json_copy_string(gp + 15, game, sizeof(game));
    free(buf.d);

    if (!title[0] && viewers < 0) return;

    LightLock_Lock(&V.lock);
    if (title[0]) memcpy(V.meta_title, title, sizeof(title));
    if (game[0])  memcpy(V.meta_game, game, sizeof(game));
    if (viewers >= 0) V.meta_viewers = viewers;
    V.meta_dirty = true;
    LightLock_Unlock(&V.lock);
}


static void metadata_thread(void *arg) {
    (void)arg;
    CURLM *session = NULL;
    u64 next = 0;
    while (V.active) {
        if (V.overlay && V.media_ready && svcGetSystemTick() >= next) {
            fetch_stream_meta(&session);
            next = svcGetSystemTick() + 60ULL * SYSCLOCK_ARM11;
        }
        video_wait(500000000LL);
    }
    if (session) curl_multi_cleanup(session);
}


/* Prefer a normal-rate feed at equal resolution. If only a faster
 * feed exists, still pace decoding normally and cap 360p presentation. */
static char *m3u8_lowest_variant(const char *body, const char *base_url,
                                 int *out_w, int *out_h, int quality) {
    if (quality < 0 || quality >= QUAL_COUNT) return NULL;
    bool low = quality == QUAL_160P || quality == QUAL_COMPAT;
    int target_w = low ? 284 : 640;
    int target_h = low ? 160 : 360;
    long best_dist = 0x7fffffff;
    char best_url[4096] = {0};
    int best_w = 0, best_h = 0;
    const char *p = body;

    while ((p = strstr(p, "#EXT-X-STREAM-INF:")) != NULL) {
        int rw = 0, rh = 0;
        const char *nl  = strchr(p, '\n');
        if (!nl) break;
        const char *rp = strstr(p, "RESOLUTION=");
        int n = 0;
        bool preferred = quality_360(quality) && playlist_standard_rate(p, nl);
        if (rp && rp < nl && playlist_avc(p, nl)) {
            const char *size = rp + 11;
            if (sscanf(size, "%4dx%4d%n", &rw, &rh, &n) != 2 || size+n > nl ||
                (size+n != nl && size[n] != ',' && size[n] != '\r'))
                rw = rh = 0;
        }

        nl++;
        while (*nl == '\r' || *nl == '\n' || *nl == ' ' || *nl == '\t') nl++;
        if (*nl && *nl != '#') {
            const char *eol = nl;
            while (*eol && *eol != '\r' && *eol != '\n') eol++;
            bool fits = quality == QUAL_COMPAT ? (rw <= 320 && rh <= 160) :
                                                 (rw <= 640 && rh <= 360);
            if (fits && rw > 0 && rh > 0 && eol > nl &&
                (size_t)(eol - nl) < sizeof(best_url)) {
                /* distance from target resolution */
                long dw = rw - target_w, dh = rh - target_h;
                long dist = 2*(dw*dw + dh*dh) - (preferred && rh == 360);
                if (dist < best_dist) {
                    size_t l = (size_t)(eol - nl);
                    best_dist = dist;
                    memcpy(best_url, nl, l);
                    best_url[l] = 0;
                    best_w = rw; best_h = rh;
                }
            }
        }
        p = nl;
    }

    /* A few Twitch edge cases return a media playlist directly instead of a
     * master playlist.  Treat that URL as the requested fallback resolution. */
    if (!best_url[0] && strstr(body, "#EXTINF:")) {
        if (out_w) *out_w = target_w;
        if (out_h) *out_h = target_h;
        return strdup(base_url);
    }
    if (!best_url[0]) return NULL;
    if (out_w) *out_w = best_w;
    if (out_h) *out_h = best_h;
    return resolve_url(best_url, base_url);
}


/* MPEG-TS demuxer */
static struct {
    int  pmt_pid, vid_pid, video_cc;
    /* A video NAL can span several PES payloads. Reserve a bounded
     * prefix before the current PES for the previous unfinished NAL. */
    u8 storage[NAL_MAX + PES_MAX];
    u8 *pes;
    int pes_len, tail;
    bool pes_valid;
    /* audio (AAC ADTS, stream_type 0x0F) */
    int  aud_pid;
    u8   apes[APES_MAX];
    int  apes_len;
    bool apes_valid;
} TS;

static void ts_reset(void) {
    TS.pes = TS.storage + NAL_MAX;
    TS.tail = 0;
    TS.video_cc = -1;
    TS.pmt_pid = -1; TS.vid_pid = -1; TS.pes_len = 0; TS.pes_valid = false;
    TS.aud_pid = -1; TS.apes_len = 0; TS.apes_valid = false;
}


/* The decoder owns the parameter cache. Replay the matching SPS/PPS after
 * a gap even if the next keyframe does not repeat the headers in-band. */
typedef struct {
    u8 bytes[1024];
    unsigned len, id, sps;
} SavedPps;

static struct {
    AvcPicture pic;
    u8 sps[2048];
    unsigned sps_len;
    SavedPps pps[8];
    unsigned next_pps, active_pps;
    bool configured, synced;
    unsigned unit_len;
    bool has_slice;
    u64 last_dts;
    bool have_dts;
} decoder;

static void lose_picture(void) {
    TS.tail = 0;
    if (V.quality == QUAL_COMPAT && decoder.configured) compat_reset();
    decoder.unit_len = 0;
    decoder.has_slice = decoder.have_dts = false;
    decoder.synced = decoder.configured = false;
    reset_cadence();
    s_pace_tick = 0;
    V.recovering = true;
}

static void bad_video(void) {
    lose_picture();
}

static void clear_parameters(void) {
    lose_picture();
    memset(&decoder, 0, sizeof(decoder));
}

static void incompatible_video(void) {
    V.unsupported = true;
    clear_parameters();
}

static void save_sps(const u8 *data, unsigned len) {
    if (len == decoder.sps_len && !memcmp(decoder.sps, data, len)) return;
    AvcPicture p;
    if (len > sizeof(decoder.sps) || !avc_sps(data, len, &p)) {
        incompatible_video();
        return;
    }
    /* The playlist alone cannot authorize a larger picture. Verify the
     * coded stride, crop and reference count before configuring MVD. */
    bool fits = p.width <= 640 && p.height <= 360 && p.stride <= 640 && p.rows <= 368;
    if (V.quality == QUAL_COMPAT)
        fits = p.width <= 320 && p.height <= 160 && p.stride <= 320 && p.rows <= 160;
    if (!fits || p.stride > TEX_W || p.rows > TEX_H) {
        incompatible_video();
        return;
    }
    clear_parameters();
    V.unsupported = false;
    decoder.pic = p;
    memcpy(decoder.sps, data, len);
    decoder.sps_len = len;
}

static SavedPps *find_pps(unsigned id) {
    for (unsigned i = 0; i < 8; ++i)
        if (decoder.pps[i].len && decoder.pps[i].id == id) return &decoder.pps[i];
    return NULL;
}

static void save_pps(const u8 *data, unsigned len) {
    unsigned id, sps;
    if (len > sizeof(decoder.pps[0].bytes) || !avc_pps(data, len, &id, &sps)) {
        clear_parameters();
        return;
    }
    SavedPps *slot = find_pps(id);
    if (slot && slot->len == len && !memcmp(slot->bytes, data, len)) return;
    if (!slot) slot = &decoder.pps[decoder.next_pps++ % 8];
    if (decoder.configured && id == decoder.active_pps) lose_picture();
    slot->len = len;
    slot->id = id;
    slot->sps = sps;
    memcpy(slot->bytes, data, len);
}

static void configure_picture(void) {
    const AvcPicture *p = &decoder.pic;
    unsigned w = p->stride, h = p->rows;
    mvdstdGenerateDefaultConfig(&V.cfg, w, h, w, h, NULL, NULL, NULL);
    V.cfg.physaddr_outdata0 = osConvertVirtToPhys(V.outbuf);
    V.outbuf[0] = V.outbuf[w*2-1] = 0x11;
    V.outbuf[(h-1)*w*2] = V.outbuf[h*w*2-1] = 0x11;
    GSPGPU_FlushDataCache(V.outbuf, w*h*2);
}

/* Resubmit only the unconsumed tail, while making forward progress.
 * A partially consumed unit is completed before honoring a stop request. */
static bool submit_nal(const u8 *data, unsigned len, bool slice, bool *ready) {
    V.nalbuf[0] = V.nalbuf[1] = 0;
    V.nalbuf[2] = 1;
    memcpy(V.nalbuf + 3, data, len);
    unsigned total = len + 3, left = total;
    GSPGPU_FlushDataCache(V.nalbuf, total);
    for (unsigned call = 1; call <= 32; ++call) {
        Result cr = MVDSTD_SetConfig(&V.cfg);
        /* MVD may reject SetConfig until the parameter sets arrive. */
        if (slice && (R_FAILED(cr) || cr == MVD_STATUS_BUSY)) {
            return false;
        }
        MVDSTD_ProcessNALUnitOut po = {0};
        Result r = mvdstdProcessVideoFrame(V.nalbuf + (total - left), left, 0, &po);
        if (r != MVD_STATUS_INCOMPLETEPROCESSING) {
            if (!MVD_CHECKNALUPROC_SUCCESS(r)) {
                return false;
            }
            *ready = r == MVD_STATUS_FRAMEREADY;
            return true;
        }
        if (!po.remaining_size || po.remaining_size >= left) {
            return false;
        }
        left = po.remaining_size;
    }
    return false;
}

static bool send_headers(SavedPps *pps) {
    bool ignored;
    if (!decoder.configured) {
        configure_picture();
        if (!submit_nal(decoder.sps, decoder.sps_len, false, &ignored)) return false;
    }
    if (!V.active || !submit_nal(pps->bytes, pps->len, false, &ignored)) return false;
    decoder.active_pps = pps->id;
    decoder.configured = true;
    return true;
}

static void publish_picture(AvcPicture picture, const u8 *pixels) {
    int w = picture.stride, h = picture.rows;
    LightLock_Lock(&V.lock);
    /* Publish complete pictures and exclude synchronous GX uploads. */
    bool stage = !V.uploading;
    if (stage) V.has_frame = false;
    LightLock_Unlock(&V.lock);
    if (stage) {
        for (int row = 0; row < h; row++)
            memcpy(V.stgbuf + row * TEX_W * 2, pixels + row * w * 2, w * 2);
        LightLock_Lock(&V.lock);
        V.staged_picture = picture;
        V.has_frame = true;
        V.recovering = false;
        LightLock_Unlock(&V.lock);
    }
}

static void pace_picture(void) {
    const u64 tpf = s_frame_ticks;
    u64 now = svcGetSystemTick();
    if (s_pace_tick == 0 || now > s_pace_tick + SYSCLOCK_ARM11)
        s_pace_tick = now;
    s_pace_tick += tpf;
    if (s_pace_tick > now) {
        u64 dt = s_pace_tick - now;
        video_wait((s64)(dt * 1000000000ULL / SYSCLOCK_ARM11));
    }
}

/* Never lend buffers registered with the hardware decoder to FFmpeg.
 * save_sps bounds both coded dimensions before accepting software slices. */
static u8 compat_unit[NAL_MAX + INPUT_PAD] __attribute__((aligned(32)));
static u16 compat_rgb[320 * 160] __attribute__((aligned(32)));

static void software_picture(unsigned width, unsigned height) {
    if (!V.active) return;
    AvcPicture p = decoder.pic;
    p.width = width;
    p.height = height;
    p.left = p.top = 0;
    p.stride = (width + 15) & ~15u;
    p.rows = (height + 15) & ~15u;
    publish_picture(p, (const u8*)compat_rgb);
    pace_picture();
}

/* Never submit an incomplete picture when a segment or slice is damaged. */
static bool append_nal(const u8 *data, unsigned len) {
    if (len > NAL_MAX - 4 || decoder.unit_len > NAL_MAX - 4 - len) {
        lose_picture();
        return false;
    }
    u8 *p = compat_unit + decoder.unit_len;
    p[0] = p[1] = p[2] = 0;
    p[3] = 1;
    memcpy(p + 4, data, len);
    decoder.unit_len += len + 4;
    return true;
}

static void finish_picture(void) {
    if (!decoder.has_slice || !V.active) return;
    unsigned len = decoder.unit_len;
    decoder.unit_len = 0;
    decoder.has_slice = false;
    memset(compat_unit + len, 0, INPUT_PAD);
    if (!compat_decode(compat_unit, len, compat_rgb, decoder.pic.stride,
                       decoder.pic.rows, software_picture)) {
        lose_picture();
    }
}

static void software_slice(const u8 *data, unsigned len, unsigned first, SavedPps *pps) {
    if (!decoder.has_slice && first) { bad_video(); return; }
    if (!decoder.configured || decoder.active_pps != pps->id) {
        if (!compat_open()) { incompatible_video(); return; }
        if (!append_nal(decoder.sps, decoder.sps_len) || !append_nal(pps->bytes, pps->len)) return;
        decoder.configured = true;
        decoder.active_pps = pps->id;
    }
    if (!append_nal(data, len)) return;
    decoder.has_slice = true;
    decoder.synced = true;
}

static void nal_feed(const u8 *data, int len) {
    if (!V.active || len <= 0) return;
    int type = data[0] & 31;
    if (len > NAL_MAX - 3) {
        if (type == 7 || type == 8) clear_parameters();
        else if (type <= 5) lose_picture();
        return;
    }
    if (type == 7 || type == 8 || type == 9) finish_picture();
    if (type == 7) { save_sps(data, len); return; }
    if (type == 8) { save_pps(data, len); return; }
    if (type != 1 && type != 5) return; /* AUD, SEI and filler carry no pixels */

    unsigned first, id;
    if (!avc_slice(data, len, &first, &id)) { bad_video(); return; }
    if (first == 0) {
        finish_picture();
        if (!V.active) return;
    }
    bool key = type == 5 && first == 0;
    if (!decoder.synced && !key) { V.recovering = true; return; }
    SavedPps *pps = find_pps(id);
    if (!decoder.sps_len || !pps || pps->sps != decoder.pic.id ||
        first >= (decoder.pic.stride / 16) * (decoder.pic.rows / 16)) {
        bad_video();
        return;
    }
    if (V.quality == QUAL_COMPAT) {
        software_slice(data, len, first, pps);
        return;
    }
    if ((!decoder.configured || decoder.active_pps != id) && !send_headers(pps)) {
        lose_picture();
        return;
    }

    bool ready = false;
    if (!V.active || !submit_nal(data, len, true, &ready)) {
        lose_picture();
        return;
    }
    if (!V.active) return;
    if (key) decoder.synced = true;
    if (ready) {
        int w = decoder.pic.stride, h = decoder.pic.rows;
        GSPGPU_InvalidateDataCache(V.outbuf, w * h * 2);

        /* sentinel corners (0x11): changed => MVD wrote THIS frame */
        bool wrote = (V.outbuf[0] != 0x11 ||
                      V.outbuf[w * 2 - 1] != 0x11 ||
                      V.outbuf[(w * h * 2) - (w * 2)] != 0x11 ||
                      V.outbuf[w * h * 2 - 1] != 0x11);

        if (wrote) {
            if (display_due(decoder.pic.height)) publish_picture(decoder.pic, V.outbuf);

            /* re-arm sentinels for the next frame check */
            V.outbuf[0] = 0x11;
            V.outbuf[w * 2 - 1] = 0x11;
            V.outbuf[(w * h * 2) - (w * 2)] = 0x11;
            V.outbuf[w * h * 2 - 1] = 0x11;
            GSPGPU_FlushDataCache(V.outbuf, w * h * 2);
        }

        if (wrote) pace_picture();
    }
}


/* A PES start is not an H.264 boundary. Amazon Music places the last
 * bytes of its keyframe in the following PES, before that picture's AUD. */
static void pes_flush(bool last) {
    if (!TS.pes_valid) return;
    if (TS.pes_len < 9 || 9 + TS.pes[8] >= TS.pes_len ||
        TS.pes[0] || TS.pes[1] || TS.pes[2] != 1 ||
        ((TS.pes[4] || TS.pes[5]) && 6 + (TS.pes[4] * 256 + TS.pes[5]) > TS.pes_len)) {
        bad_video();
        TS.pes_len = 0;
        TS.pes_valid = false;
        return;
    }
    int hdr = 9 + TS.pes[8];
    /* Prefer DTS because PTS jumps backwards for reordered B pictures.
     * Honor 33-bit wrap and reject invalid marker bits and large gaps. */
    int flags = TS.pes[7] >> 6;
    int bytes = flags == 3 ? 10 : 5;
    if (flags >= 2 && TS.pes[8] >= bytes) {
        const u8 *t = TS.pes + 9 + bytes - 5;
        if ((t[0] >> 4) == (flags == 3 ? 1 : 2) && (t[0] & t[2] & t[4] & 1)) {
            u64 dts = ((u64)(t[0] & 14) << 29) | ((u64)t[1] << 22) |
                      ((u64)(t[2] & 254) << 14) | ((u64)t[3] << 7) | (t[4] >> 1);
            u64 delta = (dts - decoder.last_dts) & ((1ULL << 33) - 1);
            if (decoder.have_dts && delta >= 1385 && delta <= 9000)
                s_frame_ticks = delta * SYSCLOCK_ARM11 / 90000;
            decoder.last_dts = dts;
            decoder.have_dts = true;
        }
    }
    u8 *h = TS.pes + hdr;
    int hlen = TS.pes_len - hdr;
    if (TS.tail) {
        h -= TS.tail;
        hlen += TS.tail;
        memmove(h, TS.storage, TS.tail);
        TS.tail = 0;
    }
    int i = 0;
    while (V.active && i < hlen-3) {
        bool sc4 = (i+3 < hlen) &&
                   h[i]==0 && h[i+1]==0 && h[i+2]==0 && h[i+3]==1;
        bool sc3 = h[i]==0 && h[i+1]==0 && h[i+2]==1;
        if (!sc3 && !sc4) { i++; continue; }
        int start = sc4 ? i+4 : i+3;
        int j = start+1;
        while (j < hlen-2) {
            if (h[j]==0 && h[j+1]==0 && h[j+2]==1) break;
            if (j+3 < hlen &&
                h[j]==0 && h[j+1]==0 && h[j+2]==0 && h[j+3]==1) break;
            j++;
        }
        if (j >= hlen-2) {
            if (!last) break;
            j = hlen;
        }
        nal_feed(h+start, j-start);
        i = j;
    }
    if (!last && i < hlen && V.active) {
        if (hlen - i > NAL_MAX) {
            lose_picture();
        } else {
            TS.tail = hlen - i;
            memmove(TS.storage, h+i, TS.tail);
        }
    }
    if (last) finish_picture();
    TS.pes_len = 0; TS.pes_valid = false;
}


/* Flush a completed audio PES: hand the ADTS payload to the decoder. */
static void apes_flush(void) {
    if (!TS.apes_valid || TS.apes_len < 9) { TS.apes_len = 0; TS.apes_valid = false; return; }
    int hdr = 9 + TS.apes[8];
    if (hdr < TS.apes_len && decoder.synced)
        audio_feed(TS.apes + hdr, TS.apes_len - hdr);
    TS.apes_len = 0; TS.apes_valid = false;
}


static void ts_packet(const u8 *p) {
    if (p[0] != 0x47) {
        TS.pes_valid = false;
        TS.pes_len = 0;
        bad_video();
        return;
    }
    int pid   = ((p[1]&0x1F)<<8) | p[2];
    bool pusi = (p[1]>>6) & 1;
    int afc   = (p[3]>>4) & 3;
    int off   = 4;
    if (afc & 2) off += 1+p[4];
    if (!(afc & 1) || off >= 188) return;
    const u8 *pay = p+off; int plen = 188-off;

    if ((pid == 0 && TS.pmt_pid < 0) || (pid == TS.pmt_pid && TS.vid_pid < 0)) {
        /* Only parse complete single-packet program tables. */
        if (!pusi || 1 + pay[0] + 3 > plen) return;
        int start = 1 + pay[0];
        const u8 *section = pay + start;
        int size = 3 + (((section[1] & 0x0f) << 8) | section[2]);
        if (size > plen - start || size < 12) return;
        int end = size - 4; /* CRC */
        if (pid == 0 && section[0] == 0) {
            for (int i = 8; i + 4 <= end; i += 4) {
                if (section[i] || section[i+1]) {
                    TS.pmt_pid = ((section[i+2] & 0x1f) << 8) | section[i+3];
                    break;
                }
            }
        } else if (pid == TS.pmt_pid && section[0] == 2 && end >= 12) {
            int i = 12 + (((section[10] & 0x0f) << 8) | section[11]);
            while (i + 5 <= end) {
                const u8 *es = section + i;
                i += 5 + (((es[3] & 0x0f) << 8) | es[4]);
                if (i > end) break;
                int epid = ((es[1] & 0x1f) << 8) | es[2];
                if (es[0] == 0x1B && TS.vid_pid < 0) TS.vid_pid = epid;
                if (es[0] == 0x0F && TS.aud_pid < 0) TS.aud_pid = epid;
            }
        }
    } else if (pid==TS.vid_pid) {
        int cc = p[3] & 15;
        bool discontinuity = (afc & 2) && p[4] && (p[5] & 0x80);
        bool damaged = (p[1] & 0x80) || (p[3] & 0xc0);
        if (!damaged && !discontinuity && TS.video_cc == cc) return;
        if (damaged || discontinuity ||
            (TS.video_cc >= 0 && cc != ((TS.video_cc+1) & 15))) {
            TS.pes_len = 0;
            TS.pes_valid = false;
            bad_video();
        }
        TS.video_cc = cc;
        if (damaged) return;
        if (pusi) pes_flush(false);
        if (pusi) TS.pes_valid = true;
        if (TS.pes_valid) {
            int copy = plen;
            if (TS.pes_len+copy > PES_MAX) {
                lose_picture();
                TS.pes_len = 0;
                TS.pes_valid = false;
                return;
            }
            if (copy > 0) {
                memcpy(TS.pes+TS.pes_len, pay, copy);
                TS.pes_len += copy;
            }
        }
    } else if (pid==TS.aud_pid) {
        if (pusi) apes_flush();
        if (pusi) TS.apes_valid = true;
        if (TS.apes_valid) {
            int copy = plen;
            if (TS.apes_len+copy > APES_MAX) {
                TS.apes_len = 0;
                TS.apes_valid = false;
                return;
            }
            if (copy > 0) {
                memcpy(TS.apes+TS.apes_len, pay, copy);
                TS.apes_len += copy;
            }
        }
    }
}

/* Twitch serves both MPEG-TS and fragmented MP4 HLS.  The 3DS decoder needs
 * Annex-B H.264 NAL units, so keep a small fMP4 parser for CMAF channels. */
typedef struct { u32 scale, duration, size; } TrackDefaults;

static struct {
    TrackDefaults video, audio;
    int video_track;
    int audio_track;
    int nal_length_size;
} MP4;

static u32 mp4_u32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
           ((u32)p[2] << 8) | (u32)p[3];
}

static u32 mp4_type(const char *s) {
    return ((u32)(u8)s[0] << 24) | ((u32)(u8)s[1] << 16) |
           ((u32)(u8)s[2] << 8) | (u32)(u8)s[3];
}

static bool mp4_next_box(const u8 *data, size_t len, size_t *pos,
                         u32 *type, const u8 **payload, size_t *payload_len,
                         size_t *box_len) {
    if (!data || !pos || *pos > len || len - *pos < 8) return false;
    const u8 *box = data + *pos;
    u64 size = mp4_u32(box);
    size_t header = 8;
    if (size == 1) {
        if (len - *pos < 16) return false;
        size = ((u64)mp4_u32(box + 8) << 32) | mp4_u32(box + 12);
        header = 16;
    } else if (size == 0) {
        size = len - *pos;
    }
    if (size < header || size > len - *pos || size > SIZE_MAX) return false;
    *type = mp4_u32(box + 4);
    *payload = box + header;
    *payload_len = (size_t)size - header;
    if (box_len) *box_len = (size_t)size;
    *pos += (size_t)size;
    return true;
}

static bool mp4_find_box(const u8 *data, size_t len, u32 wanted, int depth,
                         const u8 **payload, size_t *payload_len) {
    if (!data || depth > 8) return false;
    size_t pos = 0;
    u32 type;
    const u8 *p;
    size_t plen, blen;
    while (mp4_next_box(data, len, &pos, &type, &p, &plen, &blen)) {
        if (type == wanted) {
            if (payload) *payload = p;
            if (payload_len) *payload_len = plen;
            return true;
        }
        if (type != mp4_type("mdat") && mp4_find_box(p, plen, wanted,
                                                       depth + 1, payload,
                                                       payload_len))
            return true;
    }
    return false;
}

/* Store only complete AVC parameter sets. avc3 may provide them in-band. */
static bool mp4_read_avcc(const u8 *data, size_t len) {
    if (!data || len < 7 || data[0] != 1) return false;
    MP4.nal_length_size = (data[4] & 3) + 1;
    size_t pos = 5;
    for (int group = 0; group < 2; group++) {
        if (pos >= len) return false;
        int count = data[pos++] & (group == 0 ? 31 : 255);
        for (int set = 0; set < count; set++) {
            if (len - pos < 2) return false;
            unsigned n = (data[pos] << 8) | data[pos + 1];
            pos += 2;
            if (!n || n > len - pos || (data[pos] & 31) != 7 + group) return false;
            nal_feed(data + pos, (int)n);
            pos += n;
        }
    }
    return true;
}

static void mp4_parse_init(const u8 *data, size_t len) {
    clear_parameters();
    memset(&MP4, 0, sizeof(MP4));
    MP4.video_track = MP4.audio_track = -1;
    const u8 *moov = NULL;
    size_t moov_len = 0;
    if (!mp4_find_box(data, len, mp4_type("moov"), 0, &moov, &moov_len)) {
        return;
    }

    MP4.nal_length_size = 4;
    size_t pos = 0;
    u32 type;
    const u8 *trak;
    size_t trak_len, box_len;
    while (mp4_next_box(moov, moov_len, &pos, &type, &trak, &trak_len, &box_len)) {
        if (type != mp4_type("trak")) continue;
        const u8 *tkhd = NULL, *hdlr = NULL, *stsd = NULL;
        size_t tkhd_len = 0, hdlr_len = 0, stsd_len = 0;
        if (!mp4_find_box(trak, trak_len, mp4_type("tkhd"), 0, &tkhd, &tkhd_len) ||
            !mp4_find_box(trak, trak_len, mp4_type("hdlr"), 0, &hdlr, &hdlr_len) ||
            !mp4_find_box(trak, trak_len, mp4_type("stsd"), 0, &stsd, &stsd_len) ||
            tkhd_len < 16 || hdlr_len < 12 || stsd_len < 8)
            continue;

        if (tkhd[0] == 1 && tkhd_len < 24) continue;
        int track_id = (int)mp4_u32(tkhd + (tkhd[0] == 1 ? 20 : 12));
        if (track_id <= 0) continue;
        u32 handler = mp4_u32(hdlr + 8);
        const u8 *mdhd;
        size_t mdhd_len;
        u32 scale = 0;
        if (mp4_find_box(trak, trak_len, mp4_type("mdhd"), 0, &mdhd, &mdhd_len) &&
            mdhd_len && mdhd_len >= (mdhd[0] == 1 ? 24u : 16u))
            scale = mp4_u32(mdhd + (mdhd[0] == 1 ? 20 : 12));
        if (handler == mp4_type("vide")) {
            MP4.video.scale = scale;
        } else if (handler == mp4_type("soun")) {
            MP4.audio_track = track_id;
            MP4.audio.scale = scale;
        }

        int entries = (int)mp4_u32(stsd + 4);
        size_t ep = 8;
        for (int entry = 0; entry < entries && ep + 8 <= stsd_len; entry++) {
            u32 esize = mp4_u32(stsd + ep);
            u32 etype = mp4_u32(stsd + ep + 4);
            if (esize < 8 || esize > stsd_len - ep) break;
            size_t child_off = (etype == mp4_type("avc1") || etype == mp4_type("avc3")) ? 86 :
                               (etype == mp4_type("mp4a")) ? 36 : 8;
            if (child_off < esize) {
                const u8 *avcc = NULL;
                size_t avcc_len = 0;
                if (handler == mp4_type("vide") &&
                    (etype == mp4_type("avc1") || etype == mp4_type("avc3")) &&
                    mp4_find_box(stsd + ep + child_off, esize - child_off,
                                 mp4_type("avcC"), 0, &avcc, &avcc_len)) {
                    if (mp4_read_avcc(avcc, avcc_len)) MP4.video_track = track_id;
                    else { clear_parameters(); bad_video(); }
                }
            }
            ep += esize;
        }
    }
    const u8 *mvex;
    size_t mvex_len;
    if (mp4_find_box(moov, moov_len, mp4_type("mvex"), 0, &mvex, &mvex_len)) {
        pos = 0;
        while (mp4_next_box(mvex, mvex_len, &pos, &type, &trak, &trak_len, NULL)) {
            if (type != mp4_type("trex") || trak_len < 24) continue;
            int id = (int)mp4_u32(trak + 4);
            TrackDefaults *t = id == MP4.video_track ? &MP4.video :
                               id == MP4.audio_track ? &MP4.audio : NULL;
            if (t) {
                t->duration = mp4_u32(trak + 12);
                t->size = mp4_u32(trak + 16);
            }
        }
    }
    if (MP4.video_track < 0) incompatible_video();
}

static void mp4_decode_video_sample(const u8 *data, size_t len) {
    if (!data || !len) return;
    /* Check the complete sample before accepting any slices from it. */
    size_t pos = 0;
    int nbytes = MP4.nal_length_size > 0 ? MP4.nal_length_size : 4;
    for (int pass = 0; pass < 2; pass++) {
        pos = 0;
        while (V.active && pos < len) {
            if ((size_t)nbytes > len - pos) { bad_video(); return; }
            u32 n = 0;
            for (int i = 0; i < nbytes; i++) n = (n << 8) | data[pos + i];
            pos += nbytes;
            if (!n || n > len - pos) { bad_video(); return; }
            if (pass) nal_feed(data + pos, (int)n);
            pos += n;
        }
    }
    finish_picture();
}

/* Only the decoder uses this storage. Index samples in place to interleave
 * tracks without heap allocations or another copy of the segment. */
#define MP4_MAX_SAMPLES 1024
typedef struct {
    const u8 *data;
    u32 size, duration;
} Mp4Sample;
typedef struct {
    Mp4Sample samples[MP4_MAX_SAMPLES];
    u32 count;
} Mp4Track;
static Mp4Track video_samples, audio_samples;

static bool mp4_index_traf(const u8 *traf, size_t len, size_t moof_offset,
                           const u8 *segment, size_t begin, size_t end, size_t *cursor) {
    const u8 *tfhd;
    size_t header;
    if (!mp4_find_box(traf, len, mp4_type("tfhd"), 0, &tfhd, &header) || header < 8)
        return false;
    int id = (int)mp4_u32(tfhd + 4);
    if (id <= 0) return false;
    bool video = id == MP4.video_track;
    if (!video && id != MP4.audio_track) return true;
    Mp4Track *track = video ? &video_samples : &audio_samples;
    TrackDefaults defaults = video ? MP4.video : MP4.audio;
    u32 flags = mp4_u32(tfhd);
    size_t pos = 8, base = moof_offset;
    if (flags & 1) {
        if (header < 16 || mp4_u32(tfhd + 8)) return false;
        base = mp4_u32(tfhd + 12);
        pos += 8;
    }
    if (flags & 2) pos += 4;
    if (flags & 8) {
        if (pos + 4 > header) return false;
        defaults.duration = mp4_u32(tfhd + pos);
        pos += 4;
    }
    if (flags & 16) {
        if (pos + 4 > header) return false;
        defaults.size = mp4_u32(tfhd + pos);
        pos += 4;
    }
    if (flags & 32) pos += 4;
    if (pos > header) return false;

    pos = 0;
    while (V.active && pos < len) {
        const u8 *run;
        size_t size;
        u32 type;
        if (!mp4_next_box(traf, len, &pos, &type, &run, &size, NULL)) return false;
        if (type != mp4_type("trun")) continue;
        if (size < 8) return false;
        u32 f = mp4_u32(run);
        u32 count = mp4_u32(run + 4);
        if (count > MP4_MAX_SAMPLES - track->count) return false;
        size_t rp = 8;
        if (f & 1) {
            if (size < 12) return false;
            int64_t offset = (int64_t)base + (int32_t)mp4_u32(run + rp);
            if (offset < (int64_t)begin || offset > (int64_t)end) return false;
            *cursor = (size_t)offset;
            rp += 4;
        }
        if (f & 4) rp += 4;
        size_t stride = 4 * (!!(f & 0x100) + !!(f & 0x200) +
                             !!(f & 0x400) + !!(f & 0x800));
        if (rp > size || count * stride > size - rp) return false;
        for (u32 i = 0; i < count; i++, rp += stride) {
            u32 dur = (f & 0x100) ? mp4_u32(run + rp) : defaults.duration;
            u32 bytes = (f & 0x200) ? mp4_u32(run + rp + ((f & 0x100) ? 4 : 0)) :
                                       defaults.size;
            if (!bytes || bytes > end - *cursor) return false;
            track->samples[track->count++] = (Mp4Sample){segment + *cursor, bytes, dur};
            *cursor += bytes;
        }
    }
    return V.active;
}

static u64 sample_ticks(u32 duration, u32 scale, bool video) {
    u64 ticks = scale ? (u64)duration * SYSCLOCK_ARM11 / scale : 0;
    if (ticks >= SYSCLOCK_ARM11 / 65 && ticks <= SYSCLOCK_ARM11 / 10) return ticks;
    return video ? SYSCLOCK_ARM11 / 30 : (u64)SYSCLOCK_ARM11 * 1024 / 48000;
}

static void mp4_decode_moof(const u8 *moof, size_t moof_len, size_t moof_offset,
                            const u8 *data, const u8 *mdat, size_t mdat_len) {
    size_t begin = (size_t)(mdat - data), cursor = begin;
    video_samples.count = audio_samples.count = 0;
    size_t pos = 0;
    while (V.active && pos < moof_len) {
        u32 type;
        const u8 *p;
        size_t plen;
        if (!mp4_next_box(moof, moof_len, &pos, &type, &p, &plen, NULL)) {
            bad_video();
            return;
        }
        if (type == mp4_type("traf") &&
            !mp4_index_traf(p, plen, moof_offset, data, begin, begin + mdat_len, &cursor)) {
            if (V.active) bad_video();
            return;
        }
    }
    /* Give NDSP about 85 ms of audio ahead of paced video. Whole-track
     * bursts starve the DSP, then overflow its ring on longer fragments. */
    u32 vi = 0, ai = 0;
    u64 vt = 0, at = 0;
    while (V.active && (vi < video_samples.count || ai < audio_samples.count)) {
        /* While waiting for an IDR, discard only audio whose video time
         * has already passed. Restore the normal lead as soon as we sync. */
        bool audio_due = decoder.synced ? at <= vt + SYSCLOCK_ARM11 / 12 : at < vt;
        if (ai < audio_samples.count && (vi == video_samples.count || audio_due)) {
            const Mp4Sample *a = &audio_samples.samples[ai++];
            if (decoder.synced) audio_feed_raw(a->data, (int)a->size);
            at += sample_ticks(a->duration, MP4.audio.scale, false);
        } else {
            const Mp4Sample *v = &video_samples.samples[vi++];
            s_frame_ticks = sample_ticks(v->duration, MP4.video.scale, true);
            mp4_decode_video_sample(v->data, v->size);
            vt += s_frame_ticks;
        }
    }
}

static void mp4_decode_fragment(const u8 *data, size_t len) {
    size_t pos = 0, moof_pos = 0;
    u32 type;
    const u8 *p;
    size_t plen, blen;
    const u8 *moof = NULL, *mdat = NULL;
    size_t moof_len = 0, mdat_len = 0;
    while (V.active && pos < len) {
        size_t box_pos = pos;
        if (!mp4_next_box(data, len, &pos, &type, &p, &plen, &blen)) {
            bad_video();
            return;
        }
        if (type == mp4_type("moof")) {
            moof = p;
            moof_len = plen;
            moof_pos = box_pos;
        } else if (type == mp4_type("mdat")) {
            mdat = p;
            mdat_len = plen;
            if (moof) {
                mp4_decode_moof(moof, moof_len, moof_pos, data, mdat, mdat_len);
                moof = NULL;
                mdat = NULL;
            }
        }
    }
    if (V.active && moof) bad_video();
}

static bool mp4_has_box(const u8 *data, size_t len, u32 wanted) {
    size_t pos = 0;
    u32 type;
    const u8 *payload;
    size_t payload_len, box_len;
    while (mp4_next_box(data, len, &pos, &type, &payload, &payload_len, &box_len)) {
        if (type == wanted) return true;
    }
    return false;
}


/* ═════════════════ segment pipeline ═════════════════ */

/* Fixed pool of SEG_MAX buffers — allocated once in video_init, reused
 * for the app lifetime.  Slots guarded by s_segq_lock. */
static u8  *s_seg_pool[SEG_POOL_N];
static bool s_seg_used[SEG_POOL_N];
static LightLock s_segq_lock;

static int seg_acquire(void) {
    int idx = -1;
    LightLock_Lock(&s_segq_lock);
    for (int i = 0; i < SEG_POOL_N; i++)
        if (!s_seg_used[i]) { s_seg_used[i] = true; idx = i; break; }
    LightLock_Unlock(&s_segq_lock);
    return idx;
}

static void seg_release(int idx) {
    LightLock_Lock(&s_segq_lock);
    s_seg_used[idx] = false;
    LightLock_Unlock(&s_segq_lock);
}

/* fixed-capacity write target — a segment bigger than SEG_MAX aborts the
 * transfer instead of growing the buffer */
typedef struct { u8 *d; size_t len, cap; } FixBuf;
static size_t cb_fixed(void *p, size_t s, size_t n, void *u) {
    FixBuf *b = u;
    if (!V.active || (s && n > (b->cap - b->len) / s)) return 0;
    size_t in = s*n;
    memcpy(b->d + b->len, p, in); b->len += in;
    return in;
}

/* Download a segment into a pool slot (persistent handle; the CDN
 * connection stays open).  Returns slot index or -1. */
static CURL *s_curl_seg = NULL;
static int download_segment(const char *url, size_t *out_len) {
    *out_len = 0;
    if (!V.active) return -1;
    if (!s_curl_seg) s_curl_seg = curl_easy_init();
    CURL *c = s_curl_seg;
    if (!c) return -1;
    int slot = seg_acquire();
    if (slot < 0) return -1;
    FixBuf b = { s_seg_pool[slot], 0, SEG_MAX };
    curl_easy_reset(c);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_fixed);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_abort_video);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, NULL);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    CURLcode res = transfer_run(&s_downloads, c, &V.active);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (!transfer_ok(res, code, b.len) || b.len < 8) {
        seg_release(slot);
        return -1;
    }
    *out_len = b.len;
    return slot;
}

/* Demux + decode one downloaded segment (decoder thread). */
static void decode_segment(const u8 *data, size_t len, bool is_init) {
    if (!V.active || !data || len < 8) return;
    if (is_init || (len >= 8 &&
        (memcmp(data + 4, "ftyp", 4) == 0 || memcmp(data + 4, "moov", 4) == 0))) {
        mp4_parse_init(data, len);
        if (is_init || !mp4_has_box(data, len, mp4_type("moof"))) return;
    }
    if ((len >= 8 && (memcmp(data + 4, "moof", 4) == 0 ||
                      memcmp(data + 4, "styp", 4) == 0)) ||
        mp4_has_box(data, len, mp4_type("moof"))) {
        mp4_decode_fragment(data, len);
        return;
    }

    /* Skip any ID3 header: find 3 consecutive TS sync bytes */
    size_t sync_off = 0;
    bool found = false;
    for (size_t i = 0; i + 188*2 < len; i++) {
        if (data[i] == 0x47 && data[i+188] == 0x47 && data[i+376] == 0x47) {
            sync_off = i; found = true; break;
        }
    }
    if (!found) {
        bad_video();
        return;
    }

    if (MP4.video_track > 0) {
        clear_parameters();
        memset(&MP4, 0, sizeof(MP4));
    }
    ts_reset();
    if (!decoder.have_dts) s_frame_ticks = SYSCLOCK_ARM11 / 30;
    for (size_t i = sync_off; V.active && i + 188 <= len; i += 188)
        ts_packet(data + i);
    if (!V.active) return;
    pes_flush(true);
    apes_flush();
    if (TS.vid_pid < 0) {
        bad_video();
    }
}

/* 2-slot queue of pool slot indices: downloader produces, decoder consumes. */
static struct { int slot; size_t len; bool is_init, reset; } s_segq[SEG_QUEUE_DEPTH];
static int s_segq_count = 0;
static Thread s_dec_thread = NULL;
static atomic_bool s_quality_stop;
static bool s_process_mvd;  /* Set once before creating any playback workers. */

static bool segq_push(int slot, size_t len, bool is_init, bool reset) {
    bool ok = false;
    LightLock_Lock(&s_segq_lock);
    if (s_segq_count < SEG_QUEUE_DEPTH) {
        s_segq[s_segq_count].slot = slot;
        s_segq[s_segq_count].len = len;
        s_segq[s_segq_count].is_init = is_init;
        s_segq[s_segq_count].reset = reset;
        s_segq_count++;
        ok = true;
    }
    LightLock_Unlock(&s_segq_lock);
    return ok;
}

static int segq_pop(size_t *out_len, bool *out_is_init, bool *reset) {
    int slot = -1;
    LightLock_Lock(&s_segq_lock);
    if (s_segq_count > 0) {
        *reset = s_segq[0].reset;
        slot = s_segq[0].slot;
        *out_len = s_segq[0].len;
        *out_is_init = s_segq[0].is_init;
        for (int i = 1; i < s_segq_count; i++) s_segq[i-1] = s_segq[i];
        s_segq_count--;
    }
    LightLock_Unlock(&s_segq_lock);
    return slot;
}

static bool segq_full(void) {
    LightLock_Lock(&s_segq_lock);
    bool f = (s_segq_count >= SEG_QUEUE_DEPTH);
    LightLock_Unlock(&s_segq_lock);
    return f;
}

static void segq_drain(void) {
    LightLock_Lock(&s_segq_lock);
    for (int i = 0; i < s_segq_count; i++)
        s_seg_used[s_segq[i].slot] = false;
    s_segq_count = 0;
    LightLock_Unlock(&s_segq_lock);
}

/* Give a channel change a short head start. Retain the full refill
 * window after an underrun. Initialization data never waits. */
static u64 refill_ticks(bool starting, int quality) {
    if (!starting) return 2ULL * SYSCLOCK_ARM11;
    /* Software decoding already queues pictures internally. */
    return quality == QUAL_COMPAT ? 0 : SYSCLOCK_ARM11 / 4;
}

static void dec_thread_fn(void *arg) {
    (void)arg;
    u64 empty_since = 0;
    bool starting = true;
    while (V.active) {
        size_t len = 0;
        bool is_init = false, reset = false;
        int slot = segq_pop(&len, &is_init, &reset);
        if (slot < 0) {
            u64 now = svcGetSystemTick();
            if (!empty_since) empty_since = now;
            if (now - empty_since >= SYSCLOCK_ARM11 / 4) V.buffering = true;
            video_wait(15000000LL);
            continue;
        }
        if (!is_init) {
            if (V.buffering) {
                u64 deadline = svcGetSystemTick() + refill_ticks(starting, V.quality);
                while (V.active && svcGetSystemTick() < deadline) {
                    LightLock_Lock(&s_segq_lock);
                    bool ready = s_segq_count > 0;
                    LightLock_Unlock(&s_segq_lock);
                    if (ready || V.waiting_live) break;
                    video_wait(15000000LL);
                }
                s_pace_tick = 0;
                V.buffering = false;
            }
            if (reset && V.active) {
                audio_reset();
                lose_picture();
            }
            empty_since = 0;
            starting = false;
        }
        decode_segment(s_seg_pool[slot], len, is_init);
        seg_release(slot);
    }
    /* With per-stream MVD, let the UI keep polling while a quality
     * change releases the decoder. Nobody reuses buffers until our join.
     * A process session stays open across all switches. */
    if (!s_process_mvd && s_quality_stop && V.quality != QUAL_COMPAT && V.mvd_ok) {
        mvdstdExit();
        V.mvd_ok = false;
    }
}

static bool queue_download(const char *url, bool init, bool reset) {
    while (V.active && segq_full()) video_wait(30000000LL);
    if (!V.active) return false;
    size_t len;
    int slot = download_segment(url, &len);
    if (slot < 0) return false;
    if (!V.active || (init && !mp4_has_box(s_seg_pool[slot], len, mp4_type("moov"))) ||
        !segq_push(slot, len, init, reset)) {
        seg_release(slot);
        return false;
    }
    return true;
}

static void stream_session(PlaylistCursor *last) {
    char *init_url = NULL;
    bool map_changed = V.media_ready;

    bool token_ok = false;
    for (int attempt = 0; attempt < 3 && V.active; attempt++) {
        if (fetch_hls_url()) { token_ok = true; break; }
        video_wait(400000000LL);
    }
    if (!V.active) return;
    if (!token_ok) {
        mark_offline();
        return;
    }

    char *master = NULL;
    for (int attempt = 0; attempt < 3 && V.active && !master; attempt++) {
        master = http_get(V.hls_url, NULL);
        if (!master) {
            video_wait(400000000LL);
        }
    }
    if (!V.active) { free(master); return; }
    if (!master) {
        mark_offline();
        return;
    }

    char *var = m3u8_lowest_variant(master, V.hls_url, NULL, NULL, V.quality);
    free(master);
    if (!var) {
        if (V.quality == QUAL_COMPAT) V.unsupported = true;
        else mark_offline();
        return;
    }
    char *variant_url = var;
    unsigned failures = 0;
    u64 last_progress = svcGetSystemTick();
    while (V.active) {
        while (V.active && segq_full()) video_wait(30000000LL);
        if (!V.active) break;
        char *media = http_get(variant_url, NULL);
        if (!media) {
            if (++failures >= 3) break;
            video_wait(500000000LL);
            continue;
        }
        PlaylistEntry entry;
        PlaylistResult result = playlist_pick(media, V.quality == QUAL_360P_ADFREE, last, &entry);
        V.waiting_live = result == PLAYLIST_FILTERED;
        if (result != PLAYLIST_READY) {
            free(media);
            if (result == PLAYLIST_FILTERED) last_progress = svcGetSystemTick();
            if (svcGetSystemTick() - last_progress > 20ULL * SYSCLOCK_ARM11) {
                /* A restarted broadcast can reset its sequence to zero. */
                memset(last, 0, sizeof(*last));
                break;
            }
            video_wait(300000000LL);
            continue;
        }
        bool ok = true;
        if (entry.map) {
            char *map = resolve_url(entry.map, variant_url);
            if (!map) ok = false;
            else if (!init_url || strcmp(map, init_url)) {
                ok = queue_download(map, true, false);
                if (ok) {
                    free(init_url);
                    init_url = map;
                    map = NULL;
                    map_changed |= last->uri[0] != 0;
                }
            }
            free(map);
        } else if (init_url) {
            free(init_url);
            init_url = NULL;
            map_changed = true;
        }
        char *seg = ok ? resolve_url(entry.uri, variant_url) : NULL;
        if (seg && queue_download(seg, false, entry.discontinuity || map_changed)) {
            strcpy(last->uri, entry.uri);  /* bounded by playlist_pick */
            last->numbered = entry.numbered;
            last->sequence = entry.sequence;
            map_changed = false;
            V.media_ready = true;
            last_progress = svcGetSystemTick();
            failures = 0;
            LightLock_Lock(&V.lock);
            V.offline = false;
            LightLock_Unlock(&V.lock);
        } else {
            ++failures;
            video_wait(300000000LL);
        }
        free(seg);
        free(media);
        if (failures >= 3) break;
    }
    free(init_url);
    free(variant_url);
}

static void vid_thread(void *arg) {
    (void)arg;
    PlaylistCursor last = {0};
    unsigned failures_since_data = 0;
    while (V.active) {
        u64 previous = last.sequence;
        stream_session(&last);
        if (last.sequence != previous) failures_since_data = 0;
        if (!V.active || V.unsupported) break;
        /* Restart from a fresh live playlist after a network outage. Avoid
         * repeatedly requesting an expired segment or replaying old data. */
        V.waiting_live = false;
        /* Drop stale TCP and DNS cache entries only after all handles
         * have been detached. This session belongs to the downloader. */
        if (s_downloads) { curl_multi_cleanup(s_downloads); s_downloads = NULL; }
        V.usher_resolve[0] = 0;
        video_wait(V.media_ready && failures_since_data == 0 ? 1000000000LL : 10000000000LL);
        ++failures_since_data;
        if (!V.active) break;
    }
}


/* ═════════════════ public API ═════════════════ */

/* Call BEFORE C3D_Init — MVD must claim GPU resources before citro3d.
 * Returns false on old 3DS (no MVD hardware). */
bool video_mvd_preinit(void) {
    if (V.mvd_ok) return true;
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    if (!isNew) return false;
    Result r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264,
        MVD_OUTPUT_BGR565, MVD_DEFAULT_WORKBUF_SIZE, NULL);
    if (r != 0) return false;
    V.mvd_ok = true;
    return true;
}

bool video_init(void) {
    LightLock_Init(&V.lock);
    LightLock_Init(&s_segq_lock);
    LightEvent_Init(&V.stop, RESET_STICKY);
    if (!V.mvd_ok) return false;

    V.outbuf = linearMemAlign(TEX_W * TEX_H * 2, 0x1000);
    V.nalbuf = linearMemAlign(NAL_MAX + INPUT_PAD, 0x1000);
    V.stgbuf = linearAlloc(TEX_W * TEX_H * 2);
    if (!V.outbuf || !V.nalbuf || !V.stgbuf) {
        return false;
    }
    for (int i = 0; i < SEG_POOL_N; i++) {
        s_seg_pool[i] = malloc(SEG_MAX);
        s_seg_used[i] = false;
        if (!s_seg_pool[i]) {
            return false;
        }
    }
    memset(V.outbuf, 0, TEX_W * TEX_H * 2);
    memset(V.stgbuf, 0, TEX_W * TEX_H * 2);
    GSPGPU_FlushDataCache(V.outbuf, TEX_W * TEX_H * 2);
    GSPGPU_FlushDataCache(V.stgbuf, TEX_W * TEX_H * 2);

    if (!C3D_TexInit(&V.tex, TEX_W, TEX_H, GPU_RGB565)) return false;
    V.texture_allocated = true;
    C3D_TexSetFilter(&V.tex, GPU_LINEAR, GPU_LINEAR);
    /* clear texture memory — fresh linear heap shows as white noise */
    memset(V.tex.data, 0, TEX_W * TEX_H * 2);
    GSPGPU_FlushDataCache(V.tex.data, TEX_W * TEX_H * 2);

    V.subtex = (Tex3DS_SubTexture){ OUT_W, OUT_H,
        0.0f, 1.0f, (float)OUT_W/TEX_W, 1.0f - (float)OUT_H/TEX_H };
    V.img = (C2D_Image){ &V.tex, &V.subtex };
    V.tex_valid = false;

    /* audio is optional — video keeps working without it */
    audio_init();

    s_process_mvd = mvd_session_enable();
    V.initialized = true;
    return true;
}

void video_request_stop(void) {
    if (atomic_exchange(&V.active, false))
        LightEvent_Signal(&V.stop);
}

void video_request_quality_stop(void) {
    s_quality_stop = true;
    video_request_stop();
}

/* Check once per display frame, without blocking or freeing handles.
 * stop_workers still owns the final joins and resource cleanup. */
bool video_stop_pending(void) {
    return (s_dec_thread && threadJoin(s_dec_thread, 0) != 0) ||
           (V.thread && threadJoin(V.thread, 0) != 0) ||
           (V.metadata && threadJoin(V.metadata, 0) != 0);
}

static void close_downloads(void) {
    V.usher_resolve[0] = 0;
    if (!s_downloads) return;
    curl_multi_cleanup(s_downloads);
    s_downloads = NULL;
}

/* Only the main thread starts or stops a stream. Nothing is released until
 * the last user of that resource has exited, including on failed startup. */
static bool stop_workers(bool switching, bool same_channel) {
    bool started = V.thread || s_dec_thread || V.metadata;
    video_request_stop();
    join_worker(&s_dec_thread);
    s_quality_stop = false;
    if (V.quality == QUAL_COMPAT && started) {
        compat_close();
    }
    if (started && switching) {
        audio_reset();
    }
    join_worker(&V.thread);
    join_worker(&V.metadata);
    if (!started) {
        if (!same_channel) close_downloads();
        V.buffering = false;
        return false;
    }

    segq_drain();
    if (s_curl_pl)  { curl_easy_cleanup(s_curl_pl);  s_curl_pl = NULL; }
    if (s_curl_seg) { curl_easy_cleanup(s_curl_seg); s_curl_seg = NULL; }
    /* All requests have been detached and their workers joined. Keep
     * only curl's bounded connection cache across a quality switch. */
    if (!same_channel || !s_downloads) close_downloads();
    V.has_frame = V.tex_valid = false;
    V.unsupported = V.recovering = V.waiting_live = V.buffering = false;
    return true;
}

static void shutdown_decoder(void) {
    if (!V.mvd_ok) return;
    /* No worker is left. Keep this one session and its fixed linear
     * buffers for the next keyframe or the installed title's exit. */
    if (s_process_mvd) return;
    mvdstdExit();
    V.mvd_ok = false;
}

void video_exit(void) {
    stop_workers(false, false);
    audio_exit();
    shutdown_decoder();
    V.initialized = false;
    if (!V.mvd_ok) {
        if (V.outbuf) { linearFree(V.outbuf); V.outbuf = NULL; }
        if (V.nalbuf) { linearFree(V.nalbuf); V.nalbuf = NULL; }
    }
    if (V.stgbuf)  { linearFree(V.stgbuf); V.stgbuf = NULL; }
    for (int i = 0; i < SEG_POOL_N; i++) {
        free(s_seg_pool[i]); s_seg_pool[i] = NULL; s_seg_used[i] = false;
    }
    if (V.texture_allocated) { C3D_TexDelete(&V.tex); V.texture_allocated = false; }
}

/* MVD has already been initialized at app startup. After a switch,
 * defer reinitialization until the next hardware playback request. */
static bool prepare_decoder(int quality) {
    if (quality == QUAL_COMPAT || V.mvd_ok) return true;
    V.mvd_ok = video_mvd_preinit();
    return V.mvd_ok;
}

bool video_start(const char *channel, const char *oauth_pass,
                 const char *client_id, int quality) {
    if (!V.initialized || quality < 0 || quality >= QUAL_COUNT) return false;
    if (V.thread || s_dec_thread || V.metadata) video_stop(false);
    if (!prepare_decoder(quality)) {
        close_downloads();
        return false;
    }
    LightEvent_Clear(&V.stop);
    memset(&MP4, 0, sizeof(MP4));
    /* Even a retained service needs fresh geometry, parameters and an
     * IDR from this stream. Never publish the previous staged picture. */
    memset(&V.cfg, 0, sizeof(V.cfg));
    V.staged_picture = (AvcPicture){0};
    ts_reset();
    V.waiting_live = false;
    strncpy(V.channel,   channel,    sizeof(V.channel)-1);
    strncpy(V.oauth,     oauth_pass, sizeof(V.oauth)-1);
    strncpy(V.client_id, client_id,  sizeof(V.client_id)-1);
    V.quality = quality;
    V.hls_url[0] = 0; V.media_ready = false;
    V.has_frame = false; V.offline = false; V.active = true;
    V.buffering = true;
    V.tex_valid = false;  /* Clear old frame so loading indicator works */
    memset(&decoder, 0, sizeof(decoder));
    V.unsupported = false;
    V.recovering = false;
    V.meta_title[0] = 0; V.meta_game[0] = 0;
    V.meta_viewers = 0; V.meta_dirty = false;
    s_pace_tick = 0;
    s_frame_ticks = SYSCLOCK_ARM11 / 30;
    reset_cadence();
    segq_drain();
    /* both pipeline threads run on core 2 (New3DS extra core) */
    s_dec_thread = threadCreate(dec_thread_fn, NULL, quality == QUAL_COMPAT ? 192*1024 : 64*1024, 0x19, 2, false);
    if (s_dec_thread) V.thread = threadCreate(vid_thread,    NULL, 128*1024, 0x1A, 2, false);
    if (!s_dec_thread || !V.thread) {
        stop_workers(true, false);
        return false;
    }
    V.metadata = threadCreate(metadata_thread, NULL, 64*1024, 0x30, 2, false);
    return true;
}

void video_stop(bool same_channel) {
    if (stop_workers(true, same_channel) && V.quality != QUAL_COMPAT)
        shutdown_decoder();
}

void video_set_overlay(bool visible) { V.overlay = visible; }
bool video_waiting_for_live(void) { return V.waiting_live && V.buffering; }
bool video_buffering(void) { return V.buffering; }
bool video_recovering(void) { return V.recovering && V.active; }
bool video_unsupported(void) { return V.unsupported && V.active; }

/* Call BEFORE C3D_FrameBegin (main thread): upload pending frame. */
void video_upload_frame(void) {
    LightLock_Lock(&V.lock);
    bool ready = V.has_frame;
    AvcPicture picture = V.staged_picture;
    if (ready) {
        V.has_frame = false;
        V.uploading = true;
    }
    LightLock_Unlock(&V.lock);
    if (!ready) return;

    int th = picture.rows;
    GSPGPU_FlushDataCache(V.stgbuf, TEX_W * th * 2);
    C3D_SyncDisplayTransfer(
        (u32*)V.stgbuf,   GX_BUFFER_DIM(TEX_W, th),
        (u32*)V.tex.data, GX_BUFFER_DIM(TEX_W, th),
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565)  |
        GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_OUT_TILED(1)                       |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));

    LightLock_Lock(&V.lock);
    V.uploading = false;
    LightLock_Unlock(&V.lock);
    /* Update UVs only when the matching frame reaches the GPU. */
    V.subtex = (Tex3DS_SubTexture){ picture.width, picture.height,
        (float)picture.left/TEX_W, 1.0f - (float)picture.top/TEX_H,
        (float)(picture.left + picture.width)/TEX_W,
        1.0f - (float)(picture.top + picture.height)/TEX_H };
    V.tex_valid = true;
}

/* Draw inside a C3D frame, scaled (aspect-fit) to the 400x240 top screen. */
void video_draw_top(float x, float y) {
    if (!V.tex_valid) return;
    float w = (float)V.subtex.width;
    float h = (float)V.subtex.height;
    if (w <= 0.0f || h <= 0.0f) return;
    float sx = 400.0f / w;
    float sy = 240.0f / h;
    float s  = (sx < sy) ? sx : sy;
    float dx = x + (400.0f - w * s) * 0.5f;
    float dy = y + (240.0f - h * s) * 0.5f;
    C2D_DrawImageAt(V.img, dx, dy, 0.5f, NULL, s, s);

}

bool video_has_picture(void) {
    return V.tex_valid;
}

bool video_is_offline(void) {
    LightLock_Lock(&V.lock); bool r = V.offline; LightLock_Unlock(&V.lock);
    return r;
}
bool video_is_active(void) { return V.active; }

/* Copy fresh stream metadata; true only when new data arrived. */
bool video_poll_meta(char *title, size_t tsz, char *game, size_t gsz,
                     int *viewers) {
    bool got = false;
    LightLock_Lock(&V.lock);
    if (V.meta_dirty) {
        if (title && tsz) { strncpy(title, V.meta_title, tsz-1); title[tsz-1] = 0; }
        if (game && gsz)  { strncpy(game, V.meta_game, gsz-1);  game[gsz-1] = 0; }
        if (viewers) *viewers = V.meta_viewers;
        V.meta_dirty = false;
        got = true;
    }
    LightLock_Unlock(&V.lock);
    return got;
}
