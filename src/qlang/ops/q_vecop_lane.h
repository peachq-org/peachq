/* q_vecop_lane.h — the unit-test seam into q_vecop.c: the lane kernel as the driver calls it, and the two entry
 * points with the walk over a lane's rows chosen by the caller.  q_vecop.c is the only file in src/ that includes it. */
#ifndef QLANG_OPS_Q_VECOP_LANE_H
#define QLANG_OPS_Q_VECOP_LANE_H

#include <rayforce.h>

typedef struct vctx_s q_lane_t;

/* rows [start, end) of the lane's answer, any range; returns whether it wrote a null */
int q_vecop_lane_kernel(const q_lane_t* lane, int64_t start, int64_t end);

/* answers every one of the lane's n rows through the kernel and returns the combined null flag */
typedef int (*q_lane_walk_fn)(const q_lane_t* lane, int64_t n);

/* q_vecop_binary / q_vecop_unary with `walk` in place of the driver's own, for this call alone */
ray_t* q_vecop_binary_walked(ray_t* (*f)(ray_t*, ray_t*), ray_t* x, ray_t* y, q_lane_walk_fn walk);
ray_t* q_vecop_unary_walked(ray_t* (*f)(ray_t*), ray_t* x, q_lane_walk_fn walk);

#endif /* QLANG_OPS_Q_VECOP_LANE_H */
