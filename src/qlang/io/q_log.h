/* q_log — `-11!` streaming execute (basics/internal.md § -11!, kb/logging.md § Replaying log files) over a plain or
 * kxzipped tickerplant log, every chunk through the handle-0 console door.  `-l`/`-L` automatic logging is not here. */
#ifndef QLANG_Q_LOG_H
#define QLANG_Q_LOG_H
#include <rayforce.h>

/* y borrowed.  Owned: the long chunk count; for (-2;x) on a log that ends inside a chunk, the long pair
 * (chunks;validLength) instead of 'badtail. */
ray_t* q_log_replay(ray_t* y);

/* `get` of a general-list file whose items run past its header count (a log): every item to the end of the image
 * already in hand, decoded by the same walker as a replay.  Owned q value, or an error — 'corrupt for a torn tail. */
ray_t* q_log_records(const uint8_t* img, size_t len);
/* Same collection from a borrowed regular file with at least the log header, using a sliding window.
 * count_only returns the owned long count and still rejects a torn tail. */
ray_t* q_log_records_fd(int fd, int64_t size, int count_only);

#endif
