#pragma once
#include <curl/curl.h>
#include <stdatomic.h>
#include <stdbool.h>

/* Each worker owns its multi handle and every easy handle it attaches.
 * Check for cancellation during idle periods as well as data transfer. */
static inline CURLcode transfer_perform(CURLM **session, CURL *easy,
                                        const atomic_bool *active, bool keep_connected)
{
    if (!atomic_load(active)) return CURLE_ABORTED_BY_CALLBACK;
    if (!*session) *session = curl_multi_init();
    CURLM *multi = *session;
    if (!multi) return CURLE_OUT_OF_MEMORY;
    /* CURLM keeps idle sockets even when the easy handle is reset.
     * Only one request runs at once. Bound the number retained on long streams. */
    if (curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 4L) != CURLM_OK)
        return CURLE_FAILED_INIT;
    if (curl_multi_add_handle(multi, easy) != CURLM_OK) return CURLE_FAILED_INIT;
    CURLcode result = CURLE_RECV_ERROR;
    int running = 0;
    while (atomic_load(active)) {
        if (curl_multi_perform(multi, &running) != CURLM_OK) break;
        if (!running) {
            int left;
            CURLMsg *msg;
            while ((msg = curl_multi_info_read(multi, &left)))
                if (msg->msg == CURLMSG_DONE && msg->easy_handle == easy)
                    result = msg->data.result;
            break;
        }
        if (atomic_load(active) && curl_multi_poll(multi, NULL, 0, 50, NULL) != CURLM_OK)
            break;
    }
    if (!atomic_load(active)) result = CURLE_ABORTED_BY_CALLBACK;
    /* CONNECT_ONLY requires the easy handle to stay attached for send/recv.
     * On success the chat owner removes it at disconnect. */
    if (!keep_connected || result != CURLE_OK)
        curl_multi_remove_handle(multi, easy);
    return result;
}

static inline CURLcode transfer_run(CURLM **session, CURL *easy,
                                    const atomic_bool *active)
{
    return transfer_perform(session, easy, active, false);
}

static inline bool transfer_ok(CURLcode result, long http_status, size_t bytes)
{
    return result == CURLE_OK && http_status == 200 && bytes > 0;
}
