// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
/* Optional POSIX host adapter for the offscreen C API. Link with -pthread.
 * A single producer may have one immutable packet outstanding. The producer
 * keeps the packet and context alive, without calling the context directly,
 * until receive() returns a result or destroy() joins the worker.
 *
 * The queue owns one reusable RGBA8 allocation. Results remain available until
 * the next send or destroy. Use eop_queue_swap_pixels to retain one front
 * buffer in the caller across frames at no copy cost.
 */
#include "eop.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct EopFrameResult {
  EopContext* eop;
  const void* packet;
  size_t bytes;
  uint64_t field;
  int visible, accepted, valid;
  char error[192];
  uint8_t* pixels;
  size_t capacity;
  unsigned width, height;
  uint64_t submit_ns, read_ns;
} EopFrameResult;

typedef struct EopFrameQueue {
  pthread_t thread;
  pthread_cond_t changed;
  pthread_mutex_t lock;
  int enabled, outstanding, state;
  EopFrameResult job;
} EopFrameQueue;

enum { EOP_QUEUE_WAIT, EOP_QUEUE_WORK, EOP_QUEUE_DONE, EOP_QUEUE_EXIT };
static inline uint64_t eop_queue_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void eop_queue_render(EopFrameResult* job) {
  uint64_t start = eop_queue_now_ns();
  job->accepted = eop_submit(job->eop, job->packet, job->bytes);
  job->submit_ns = eop_queue_now_ns() - start;
  job->read_ns = 0;
  job->valid = 0;
  job->width = job->height = 0;
  job->error[0] = 0;
  if (!job->accepted) {
    snprintf(job->error, sizeof job->error, "%s", eop_last_error());
    return;
  }
  unsigned w = 0, h = 0;
  start = eop_queue_now_ns();
  if (!job->pixels || !eop_read_rgba8(job->eop,job->pixels,job->capacity,&w,&h)) {
    if (!w || !h) {
      if (!eop_read_rgba8(job->eop,NULL,0,&w,&h)) {
        if (job->visible) snprintf(job->error,sizeof job->error,"No picture: %s",eop_last_error());
        return;
      }
    }
    if (!w || !h || w>SIZE_MAX/4/h) {
      snprintf(job->error,sizeof job->error,"Invalid picture dimensions %ux%u",w,h);
      return;
    }
    size_t needed = (size_t)w*h*4;
    if (needed > job->capacity) {
      uint8_t* grown = (uint8_t*)realloc(job->pixels,needed);
      if (!grown) { snprintf(job->error,sizeof job->error,"Pixel allocation failed"); return; }
      job->pixels = grown;
      job->capacity = needed;
    }
    if (!eop_read_rgba8(job->eop,job->pixels,job->capacity,&w,&h)) {
      snprintf(job->error,sizeof job->error,"Readback failed: %s",eop_last_error());
      return;
    }
  }
  job->width = w;
  job->height = h;
  job->valid = 1;
  job->read_ns = eop_queue_now_ns()-start;
}

static void* eop_queue_worker(void* data) {
  EopFrameQueue* q = (EopFrameQueue*)data;
  pthread_mutex_lock(&q->lock);
  for (;;) {
    while (q->state != EOP_QUEUE_WORK && q->state != EOP_QUEUE_EXIT)
      pthread_cond_wait(&q->changed,&q->lock);
    if (q->state == EOP_QUEUE_EXIT) break;
    pthread_mutex_unlock(&q->lock);
    eop_queue_render(&q->job);
    pthread_mutex_lock(&q->lock);
    q->state = EOP_QUEUE_DONE;
    pthread_cond_signal(&q->changed);
  }
  pthread_mutex_unlock(&q->lock);
  return NULL;
}

/* A zero return selects the fully synchronous fallback. Either result
 * leaves a usable queue. Initialize once at a fixed address. */
static inline int eop_queue_init(EopFrameQueue* q, int threaded) {
  memset(q,0,sizeof *q);
  if (!threaded) return 0;
  if (pthread_mutex_init(&q->lock,NULL)) return 0;
  if (pthread_cond_init(&q->changed,NULL)) { pthread_mutex_destroy(&q->lock); return 0; }
  if (pthread_create(&q->thread,NULL,eop_queue_worker,q)) {
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->changed);
    return 0;
  }
  q->enabled = 1;
  return 1;
}

/* Returns zero if a previous result is still outstanding or arguments are
 * missing. A return of one transfers no ownership. Check accepted on receipt
 * for the renderer result. With visible=0, a packet may produce no picture. */
static inline int eop_queue_send(EopFrameQueue* q, EopContext* ctx, const void* packet,
                                 size_t bytes, uint64_t field, int visible) {
  if (q->outstanding || !ctx || !packet || !bytes) return 0;
  q->outstanding = 1;
  q->job.eop = ctx;
  q->job.packet = packet;
  q->job.bytes = bytes;
  q->job.field = field;
  q->job.visible = visible;
  if (q->enabled) {
    pthread_mutex_lock(&q->lock);
    q->state = EOP_QUEUE_WORK;
    pthread_cond_signal(&q->changed);
    pthread_mutex_unlock(&q->lock);
  } else {
    eop_queue_render(&q->job);
  }
  return 1;
}

/* Wait for the worker if requested. A null result leaves any unfinished
 * operation outstanding. The worker never sees the next packet until send. */
static inline const EopFrameResult* eop_queue_receive(EopFrameQueue* q, int wait) {
  if (!q->outstanding) return NULL;
  if (q->enabled) {
    pthread_mutex_lock(&q->lock);
    if (!wait && q->state != EOP_QUEUE_DONE) { pthread_mutex_unlock(&q->lock); return NULL; }
    while (q->state != EOP_QUEUE_DONE) pthread_cond_wait(&q->changed,&q->lock);
    q->state = EOP_QUEUE_WAIT;
    pthread_mutex_unlock(&q->lock);
  }
  q->outstanding = 0;
  return &q->job;
}

/* This consumes the result (valid becomes zero). Exchange a completed picture for a previous malloc-owned front allocation
 * (initially NULL, 0). The caller frees its final front allocation. */
static inline int eop_queue_swap_pixels(EopFrameQueue* q, uint8_t** front, size_t* capacity) {
  if (!front || !capacity || q->outstanding || !q->job.valid) return 0;
  uint8_t* prior = *front;
  size_t bytes = *capacity;
  *front = q->job.pixels;
  *capacity = q->job.capacity;
  q->job.pixels = prior;
  q->job.capacity = prior ? bytes : 0;
  q->job.valid = 0;
  return 1;
}

/* Finish an outstanding operation even when the caller no longer needs the
 * result. The caller still owns the packet and renderer context. */
static inline void eop_queue_destroy(EopFrameQueue* q) {
  (void)eop_queue_receive(q,1);
  if (q->enabled) {
    pthread_mutex_lock(&q->lock);
    q->state = EOP_QUEUE_EXIT;
    pthread_cond_signal(&q->changed);
    pthread_mutex_unlock(&q->lock);
    pthread_join(q->thread,NULL);
    pthread_cond_destroy(&q->changed);
    pthread_mutex_destroy(&q->lock);
  }
  free(q->job.pixels);
  memset(q,0,sizeof *q);
}
