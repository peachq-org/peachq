/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#include "core/poll.h"
#include "core/sock.h"   /* RAY_SOCK_WANT_READ — the send_fn contract */
#include "mem/sys.h"
#include <errno.h>

/* ===== Shared (platform-independent) poll helpers ===== */

void ray_poll_exit(ray_poll_t* poll, int64_t code)
{
    if (poll) poll->code = code;
}

ray_selector_t* ray_poll_get(ray_poll_t* poll, int64_t id)
{
    if (!poll || id < 0 || (uint32_t)id >= poll->n_sels)
        return NULL;
    return poll->sels[id];
}

ray_poll_buf_t* ray_poll_buf_new(int64_t size)
{
    ray_poll_buf_t* buf = (ray_poll_buf_t*)ray_sys_alloc(
        sizeof(ray_poll_buf_t) + (size_t)size);
    if (!buf) return NULL;
    buf->next   = NULL;
    buf->size   = size;
    buf->offset = 0;
    return buf;
}

void ray_poll_buf_free(ray_poll_buf_t* buf)
{
    while (buf) {
        ray_poll_buf_t* next = buf->next;
        ray_sys_free(buf);
        buf = next;
    }
}

void ray_poll_rx_request(ray_poll_t* poll, ray_selector_t* sel, int64_t size)
{
    (void)poll;
    if (sel->rx.buf) {
        /* Reuse if large enough, otherwise reallocate */
        if (sel->rx.buf->size >= size) {
            sel->rx.buf->offset = 0;
            sel->rx.buf->size   = size;
            return;
        }
        ray_poll_buf_free(sel->rx.buf);
    }
    sel->rx.buf = ray_poll_buf_new(size);
}

int ray_poll_tx_push(ray_selector_t* sel, ray_t* frame)
{
    ray_poll_tx_t* n = (ray_poll_tx_t*)ray_sys_alloc(sizeof *n);
    if (!n) return -1;
    ray_retain(frame);
    n->next   = NULL;
    n->frame  = frame;
    n->offset = 0;
    if (sel->tx.tail) sel->tx.tail->next = n;
    else              sel->tx.head       = n;
    sel->tx.tail   = n;
    sel->tx.bytes += frame->len;
    sel->tx.msgs  += 1;
    return 0;
}

static void tx_pop(ray_selector_t* sel)
{
    ray_poll_tx_t* n = sel->tx.head;
    sel->tx.head = n->next;
    if (!sel->tx.head) sel->tx.tail = NULL;
    sel->tx.bytes -= n->frame->len - n->offset;
    sel->tx.msgs  -= 1;
    ray_release(n->frame);
    ray_sys_free(n);
}

int ray_poll_tx_write(ray_selector_t* sel)
{
    sel->tx.want_read = false;
    while (sel->tx.head) {
        ray_poll_tx_t* n = sel->tx.head;
        int64_t w = sel->tx.send_fn(sel->fd, (uint8_t*)ray_data(n->frame) + n->offset,
                                    n->frame->len - n->offset);
        if (w == RAY_SOCK_WANT_READ) { sel->tx.want_read = true; return 1; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? 1 : -1;
        n->offset     += w;
        sel->tx.bytes -= w;
        if (n->offset >= n->frame->len) tx_pop(sel);
    }
    return 0;
}

int ray_poll_tx_drain(ray_poll_t* poll, ray_selector_t* sel)
{
    int  rc   = ray_poll_tx_write(sel);
    bool want = rc == 1 && !sel->tx.want_read;
    if (want != sel->tx.armed) {
        sel->tx.armed = want;
        ray_poll_arm_write(poll, sel, want);
    }
    if (rc < 0) {
        if (sel->error_fn) sel->error_fn(poll, sel);
        else               ray_poll_deregister(poll, sel->id);
    }
    return rc;
}

void ray_poll_tx_drain_all(ray_poll_t* poll)
{
    uint32_t i = 0;
    while (i < poll->n_sels) {
        ray_selector_t* sel = poll->sels[i++];
        /* a failed drain runs the close hook, which may queue on a selector already passed: start over */
        if (sel && sel->tx.head && !sel->tx.armed && ray_poll_tx_drain(poll, sel) < 0) i = 0;
    }
}

void ray_poll_tx_clear(ray_selector_t* sel)
{
    while (sel->tx.head) tx_pop(sel);
}
