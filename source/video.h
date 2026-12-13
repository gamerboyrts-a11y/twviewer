#pragma once
#include <3ds.h>
#include <stdbool.h>
#include <stddef.h>
#include <citro2d.h>
#include "quality.h"

/* Call BEFORE C3D_Init — MVD must claim GPU resources first.
 * Returns false on old 3DS (no MVD hardware). */
bool video_mvd_preinit(void);

/* Call AFTER C3D_Init/C2D_Init to set up textures and buffers. */
bool video_init(void);
void video_exit(void);

/* channel = bare name (no '#').  oauth_pass = full "PASS oauth:xxx" string.
 * quality is a VideoQuality. Maximum supported resolution is 640x360. */
bool video_start(const char *channel, const char *oauth_pass, const char *client_id, int quality);
/* Requesting a stop only signals workers. Stop/exit joins them before cleanup. */
void video_request_stop(void);
/* Once no worker is pending, video_stop can reap all handles. */
void video_request_quality_stop(void);
bool video_stop_pending(void);
/* Preserve idle connections only for an immediate same-channel quality change. */
void video_stop(bool same_channel);
void video_set_overlay(bool visible);
bool video_waiting_for_live(void);
bool video_buffering(void);
bool video_recovering(void);
bool video_unsupported(void);

/* Call BEFORE C3D_FrameBegin to upload any pending decoded frame. */
void video_upload_frame(void);

/* Call from draw_top() inside a C3D frame. */
void video_draw_top(float x, float y);

/* True once at least one decoded frame is on the texture (use to show a
 * buffering spinner until then). */
bool video_has_picture(void);

bool video_is_offline(void);
bool video_is_active(void);

/* The metadata worker refreshes the overlay while visible.
 * Returns true when fresh data was copied out. */
bool video_poll_meta(char *title, size_t tsz, char *game, size_t gsz,
                     int *viewers);
