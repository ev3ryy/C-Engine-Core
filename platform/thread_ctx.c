#include "platform/thread.h"

/* Portable: the context is made of alloc module types, so every backend gets
   the same initialization and teardown. */

b32 thread_ctx_init(ThreadCtx* ctx, u32 worker_id, usize scratch_reserve, usize frame_reserve) {
    ctx->prof = NULL;
    ctx->ev = NULL;
    ctx->worker_id = worker_id;
    ctx->job_depth = 0;
    if (!scratch_init(&ctx->scratch, scratch_reserve)) return 0;
    if (!frame_init(&ctx->frame, frame_reserve)) {
        scratch_destroy(&ctx->scratch);
        return 0;
    }
    return 1;
}

void thread_ctx_destroy(ThreadCtx* ctx) {
    frame_destroy(&ctx->frame);
    scratch_destroy(&ctx->scratch);
    ctx->prof = NULL;
    ctx->ev = NULL;
}
