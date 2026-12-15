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

#ifndef RAY_POLL_H
#define RAY_POLL_H

#include <rayforce.h>

/* Forward declarations */
typedef struct ray_poll     ray_poll_t;
typedef struct ray_selector ray_selector_t;

/* ===== Selector types ===== */

#define RAY_SEL_STDIN   0
#define RAY_SEL_SOCKET  3

/* ===== Callbacks ===== */

typedef int64_t (*ray_io_fn)(int64_t fd, uint8_t* buf, int64_t len);
typedef ray_t*  (*ray_read_fn)(ray_poll_t* poll, ray_selector_t* sel);
typedef void    (*ray_event_fn)(ray_poll_t* poll, ray_selector_t* sel);
typedef ray_t*  (*ray_poll_data_fn)(ray_poll_t* poll, ray_selector_t* sel, void* data);

/* ===== Buffer ===== */

typedef struct ray_poll_buf {
    int64_t capacity;
    int64_t size;
    int64_t offset;
    uint8_t data[];
} ray_poll_buf_t;

/* ===== Outbound queue: a block of retained frames. Only the head frame can be partially written. ===== */

#define RAY_POLL_TX_FRAMES 256

typedef struct ray_poll_tx {
    struct ray_poll_tx* next;
    unsigned            first, end;
    ray_t*              frames[RAY_POLL_TX_FRAMES];
} ray_poll_tx_t;

/* ===== Selector — one per registered fd ===== */

struct ray_selector {
    int64_t          fd;
    int64_t          id;
    uint64_t         generation;
    uint8_t          type;
    void*            data;
    ray_event_fn     open_fn;
    ray_event_fn     close_fn;
    ray_event_fn     error_fn;
    ray_poll_data_fn      data_fn;
    struct {
        ray_poll_buf_t* buf;
        ray_io_fn       recv_fn;
        ray_read_fn     read_fn;
        int64_t         deadline;  /* close at this monotonic ms, zero for none */
        bool            pending;   /* transport has bytes for the next turn */
    } rx;
    struct {
        ray_poll_tx_t* head;
        ray_poll_tx_t* tail;
        int64_t        offset;  /* bytes written from the head frame */
        int64_t        bytes;
        int64_t        msgs;
        ray_io_fn      send_fn;
        bool           armed, want_read;
        ray_poll_tx_t  local;   /* fits in the page already mapped for the selector */
    } tx;
};

/* ===== Registration ===== */

typedef struct ray_poll_reg {
    int64_t          fd;
    uint8_t          type;
    ray_event_fn     open_fn;
    ray_event_fn     close_fn;
    ray_event_fn     error_fn;
    ray_poll_data_fn      data_fn;
    ray_io_fn        recv_fn;
    ray_io_fn        send_fn;
    ray_read_fn      read_fn;
    void*            data;
} ray_poll_reg_t;

/* ===== Poll ===== */

struct ray_poll {
    int64_t          fd;       /* epoll/kqueue/iocp handle */
    int64_t          code;     /* exit code (-1 = running) */
    ray_selector_t** sels;     /* selector array */
    ray_poll_buf_t*  rx_spare; /* one idle small buffer across all selectors */
    uint32_t         n_sels;
    uint32_t         sel_cap;
    uint64_t         generation; /* a callback can reuse both a slot and its allocation */
    char             auth_secret[256]; /* password from -u/-U, empty = no auth */
    bool             restricted;       /* -u: remote evaluations restricted to the cwd */
    bool             blocked;          /* -b: remote evaluations update nothing */
    void*            timers;           /* opaque ray_timers_t*; lazily allocated */
};

/* ===== API ===== */

ray_poll_t*     ray_poll_create(void);
void            ray_poll_destroy(ray_poll_t* poll);
int64_t         ray_poll_register(ray_poll_t* poll, ray_poll_reg_t* reg);
void            ray_poll_deregister(ray_poll_t* poll, int64_t id);
int64_t         ray_poll_run(ray_poll_t* poll);
void            ray_poll_exit(ray_poll_t* poll, int64_t code);
ray_selector_t* ray_poll_get(ray_poll_t* poll, int64_t id);

void            ray_poll_rx_release(ray_poll_t* poll, ray_poll_buf_t* buf);
/* False, with no buffer attached, when size bytes cannot be allocated. */
bool            ray_poll_rx_request(ray_poll_t* poll, ray_selector_t* sel,
                                    int64_t size);

/* The outbound queue: a FIFO of frames per selector, written by whichever thread owns the selector through
 * send_fn, whose contract is ray_sock_send_some's (core/sock.h).
 * tx.bytes is what is still to write (a half-written frame counts its rest), tx.msgs the frames not fully written. */
int             ray_poll_tx_push(ray_selector_t* sel, ray_t* frame);   /* retains frame; -1 = no memory */
/* Write what goes without blocking: 0 queue empty, 1 the socket would block (tx.want_read says on which side),
 * -1 the write failed.  Touches no poll state, so it is safe inside a close. */
int             ray_poll_tx_write(ray_selector_t* sel);
/* ray_poll_tx_write plus the writable interest that finishes the job from the run loop.  A failed write closes
 * the selector (error_fn, else deregister) before -1 is returned. */
int             ray_poll_tx_drain(ray_poll_t* poll, ray_selector_t* sel);
/* Read until blocked or handed back to the loop. A synchronous caller instead stops at *done,
 * before an EOF can discard its answer. False if a callback or I/O closed the selector. */
bool            ray_poll_read(ray_poll_t* poll, ray_selector_t* sel, const bool* done);
/* Service buffered input and queued writes. Return the maximum sleep in ms (-1 if unbounded). */
int             ray_poll_prepare(ray_poll_t* poll);
void            ray_poll_tx_clear(ray_selector_t* sel);    /* drop what is unsent */
void            ray_poll_arm_write(ray_poll_t* poll, ray_selector_t* sel, bool on);   /* per backend */

#endif /* RAY_POLL_H */
