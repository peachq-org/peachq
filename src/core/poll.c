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
#include "core/timer.h"
#include "mem/sys.h"
#include <errno.h>
#include <limits.h>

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

/* Leave room for both headers in the smallest sys mapping. Larger reads still
 * allocate their exact size. A handler can re-enter the pump or close its own
 * selector, so only recycle a detached buffer once its last reader is done. */
#define RX_SMALL 4000

void ray_poll_rx_release(ray_poll_t* poll, ray_poll_buf_t* buf)
{
    if (buf && buf->capacity == RX_SMALL && !poll->rx_spare)
        poll->rx_spare = buf;
    else
        ray_sys_free(buf);
}

bool ray_poll_rx_request(ray_poll_t* poll, ray_selector_t* sel, int64_t size)
{
    ray_poll_buf_t* buf = sel->rx.buf;
    if (buf && buf->capacity < size) {
        ray_poll_rx_release(poll, buf);
        buf = NULL;
    }
    if (!buf && size <= RX_SMALL && poll->rx_spare) {
        buf = poll->rx_spare;
        poll->rx_spare = NULL;
    }
    if (!buf) {
        int64_t cap = size > RX_SMALL ? size : RX_SMALL;
        buf = ray_sys_alloc(sizeof *buf + (size_t)cap);
        if (buf) buf->capacity = cap;
    }
    if (buf) {
        buf->size = size;
        buf->offset = 0;
    }
    sel->rx.buf = buf;
    return buf != NULL;
}

int ray_poll_tx_push(ray_selector_t* sel, ray_t* frame)
{
    ray_poll_tx_t* tail = sel->tx.tail;
    if (!tail || tail->end == RAY_POLL_TX_FRAMES) {
        ray_poll_tx_t* block = tail ? ray_sys_alloc(sizeof *block) : &sel->tx.local;
        if (!block) return -1;
        block->first = block->end = 0;
        block->next = NULL;
        if (tail) tail->next = block;
        else      sel->tx.head = block;
        sel->tx.tail = tail = block;
    }
    ray_retain(frame);
    tail->frames[tail->end++] = frame;
    sel->tx.bytes += frame->len;
    sel->tx.msgs  += 1;
    return 0;
}

static void tx_pop(ray_selector_t* sel)
{
    ray_poll_tx_t* head = sel->tx.head;
    ray_t* frame = head->frames[head->first++];
    if (head->first == head->end) {
        sel->tx.head = head->next;
        if (!sel->tx.head) sel->tx.tail = NULL;
        if (head != &sel->tx.local) ray_sys_free(head);
    }
    sel->tx.bytes -= frame->len - sel->tx.offset;
    sel->tx.offset = 0;
    sel->tx.msgs -= 1;
    ray_release(frame);
}

int ray_poll_tx_write(ray_selector_t* sel)
{
    sel->tx.want_read = false;
    while (sel->tx.head) {
        ray_poll_tx_t* head = sel->tx.head;
        ray_t* frame = head->frames[head->first];
        int64_t w = sel->tx.send_fn(sel->fd, (uint8_t*)ray_data(frame) + sel->tx.offset,
                                    frame->len - sel->tx.offset);
        if (w == RAY_SOCK_WANT_READ) { sel->tx.want_read = true; return 1; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? 1 : -1;
        sel->tx.offset += w;
        sel->tx.bytes  -= w;
        if (sel->tx.offset >= frame->len) tx_pop(sel);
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

bool ray_poll_read(ray_poll_t* poll, ray_selector_t* sel, const bool* done)
{
    int64_t id = sel->id;
    uint64_t generation = sel->generation;
    if (done && !sel->rx.buf) return true;  /* detached during a callback */
    do {
        sel->rx.pending = false;
        ray_poll_buf_t* buf = sel->rx.buf;
        while (buf && sel->rx.recv_fn && buf->offset < buf->size) {
            int64_t n = sel->rx.recv_fn(sel->fd, buf->data + buf->offset, buf->size - buf->offset);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
                if (sel->error_fn) sel->error_fn(poll, sel);
                else               ray_poll_deregister(poll, id);
                return false;
            }
            buf->offset += n;
        }
        if (!sel->rx.read_fn || (buf && buf->offset < buf->size)) break;
        ray_t* obj = sel->rx.read_fn(poll, sel);
        if (ray_poll_get(poll, id) != sel || sel->generation != generation) return false;
        if (obj && sel->data_fn) {
            sel->data_fn(poll, sel, obj);
            if (ray_poll_get(poll, id) != sel || sel->generation != generation) return false;
        }
    } while (sel->rx.buf && (done ? !*done : !sel->rx.pending));
    return true;
}

int ray_poll_prepare(ray_poll_t* poll)
{
    int64_t deadline = INT64_MAX;
    bool worked = false;
    for (uint32_t i = 0; i < poll->n_sels && poll->code < 0; i++) {
        ray_selector_t* sel = poll->sels[i];
        if (!sel) continue;
        if (sel->rx.deadline && sel->rx.deadline < deadline) {
            if (sel->rx.deadline <= ray_time_now_ms()) {
                ray_poll_deregister(poll, sel->id);
                continue;
            }
            deadline = sel->rx.deadline;
        }
        /* Write before the next message. A callback can queue work on an earlier
         * handle, so sample the OS without sleeping after running one. */
        if (sel->tx.head && !sel->tx.armed && ray_poll_tx_drain(poll, sel) < 0) {
            worked = true;
            continue;
        }
        if (sel->rx.pending) {
            worked = true;
            ray_poll_read(poll, sel, NULL);
        }
    }
    if (worked || poll->code >= 0) return 0;
    if (poll->timers) {
        int64_t timer = ray_timers_next_deadline_ms(poll->timers);
        if (timer < deadline) deadline = timer;
    }
    if (deadline == INT64_MAX) return -1;
    int64_t delta = deadline - ray_time_now_ms();
    return delta <= 0 ? 0 : delta > INT_MAX ? INT_MAX : (int)delta;
}

void ray_poll_tx_clear(ray_selector_t* sel)
{
    while (sel->tx.head) tx_pop(sel);
}
