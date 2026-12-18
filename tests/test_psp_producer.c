/* SPDX-License-Identifier: GPL-3.0-only */
/* CPU-only public API contract. All addresses point into deterministic test memory. */
#include <providence/eop.h>
#include <providence/psp_producer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BASE = 0x08000000, VERTICES = 0x1000, INDICES = 0x3000 };
typedef struct Memory { uint32_t words[4096]; unsigned writes; } Memory;
static int read_ram(void* ctx, uint32_t address, void* dst, uint32_t n) {
  Memory* ram = ctx;
  uint32_t off = address - BASE;
  if (off > sizeof ram->words || n > sizeof ram->words - off) return 0;
  memcpy(dst, (uint8_t*)ram->words + off, n);
  return 1;
}
static int write_ram(void* ctx, uint32_t address, const void* src, uint32_t n) {
  Memory* ram = ctx;
  uint32_t off = address - BASE;
  if (off > sizeof ram->words || n > sizeof ram->words - off) return 0;
  memcpy((uint8_t*)ram->words + off, src, n);
  ++ram->writes;
  return 1;
}
static EopPspProducer* open_ge(Memory* m, unsigned budget) {
  EopPspMemory map = {m, read_ram, write_ram};
  return eop_psp_producer_open(&map, budget);
}
static uint32_t op(uint32_t code, uint32_t arg) { return code << 24 | (arg & 0xffffff); }
static uint32_t fp(float v) { uint32_t value; memcpy(&value, &v, sizeof v); return value >> 8; }
static unsigned checks;
#define CHECK(cond) do { ++checks; if (!(cond)) { \
  fprintf(stderr, "Failed at line %d  %s  %s\n", __LINE__, #cond, eop_last_error()); exit(1); } } while (0)

static const EopPspDisplay display = {0x04000000u,512,3,37,51};
static void expect_finish(EopPspProducer* p, unsigned id, unsigned arg) {
  NimbusGeEvent event;
  CHECK(eop_psp_producer_event(p, &event) == NGE_FINISH);
  CHECK(event.list_id == id && event.arg == arg);
  CHECK(!eop_psp_producer_event(p, &event) && !*eop_last_error());
}
static void conditional(EopPspProducer* p, Memory* m, float x, float y, float z, int clip_z, unsigned idx, int take) {
  CHECK(eop_psp_producer_reset(p));
  uint32_t* q = m->words;
  *q++ = op(0x10,0x080000);
  *q++ = op(0x12,(3u << 7) | (idx << 11));
  *q++ = op(0x01,VERTICES);
  *q++ = op(0x02,INDICES);
  for (unsigned pass = 0; pass < 3; ++pass) {
    uint32_t port = 0x3a + 2 * pass;
    unsigned rows = pass == 2 ? 4 : 3;
    *q++ = op(port,0);
    for (unsigned c=0; c<4; ++c) for (unsigned r=0; r<rows; ++r)
      *q++ = op(port+1,fp(r == c ? 1.0f : 0.0f));
  }
  *q++ = op(0x1c,(unsigned)clip_z);
  *q++ = op(0x42,fp(240)); *q++ = op(0x43,fp(-136));
  *q++ = op(0x45,fp(2048)); *q++ = op(0x46,fp(2048));
  *q++ = op(0x4c,1808<<4); *q++ = op(0x4d,1912<<4);
  *q++ = op(0xd4,0); *q++ = op(0xd5,479|(271<<10));
  *q++ = op(0x07,8);
  uint32_t jump = (uint32_t)(q-m->words+3)*4;
  *q++ = op(0x09,jump);
  *q++ = op(0x0f,1); *q++ = op(0x0c,0);
  *q++ = op(0x0f,2); *q++ = op(0x0c,0);
  float points[8][3];
  for (unsigned i=0; i<8; ++i) { points[i][0]=x; points[i][1]=y; points[i][2]=z; }
  memcpy(m->words + VERTICES/4, points, sizeof points);
  memset(m->words + INDICES/4, 0, 32);
  CHECK(eop_psp_producer_list(p,13,BASE,0) == EOP_PSP_DONE);
  expect_finish(p,13,take ? 2 : 1);
}

int main(void) {
  Memory m = {{0},0}, m2 = {{0},0};
  uint32_t* q = m.words;
  NimbusGeEvent event;
  size_t bytes = 99;
  CHECK(!eop_psp_producer_open(NULL,0) && *eop_last_error());
  CHECK(!eop_psp_producer_finish(NULL,&display,&bytes) && bytes == 0);
  EopPspProducer* p = open_ge(&m,0);
  EopPspProducer* other = open_ge(&m2,2);
  CHECK(p && other);
  CHECK(eop_psp_producer_resume(p,0) == EOP_PSP_ERROR);
  CHECK(eop_psp_producer_list(p,5,BASE+1,0)==EOP_PSP_ERROR);
  CHECK(eop_psp_producer_list(p,5,BASE,1)==EOP_PSP_ERROR);
  CHECK(eop_psp_producer_list(p,5,0x18000000,0)==EOP_PSP_ERROR);
  q[0]=op(0x10,0x080000); q[1]=op(0x0f,42); q[2]=op(0x0c,0);
  CHECK(eop_psp_producer_list(p,5,BASE,BASE+8)==EOP_PSP_STALLED);
  CHECK(!eop_psp_producer_event(p,&event));
  CHECK(eop_psp_producer_list(p,6,BASE,0)==EOP_PSP_ERROR);
  const void* first=eop_psp_producer_finish(p,&display,&bytes);
  CHECK(first && bytes && !nimbus_ge_frame_validate(first,bytes));
  CHECK(((const NimbusGeFrameHeader*)first)->field==37);
  unsigned char* copy=malloc(bytes);
  CHECK(copy != NULL);
  memcpy(copy,first,bytes);
  size_t length=bytes;
  m2.words[2]=op(0x0f,93); m2.words[3]=op(0x0c,0);
  CHECK(eop_psp_producer_list(other,17,BASE,0)==EOP_PSP_YIELD);
  CHECK(!eop_psp_producer_finish(other,&display,&bytes) && bytes==0);
  CHECK(eop_psp_producer_resume(p,0)==EOP_PSP_DONE);
  expect_finish(p,5,42);
  CHECK(eop_psp_producer_resume(other,0)==EOP_PSP_DONE);
  expect_finish(other,17,93);
  CHECK(eop_psp_producer_list(p,6,BASE+0x4000,0)==EOP_PSP_ERROR);
  CHECK(strstr(eop_psp_producer_last_error(p),"unmapped") != NULL);
  CHECK(!strcmp(eop_psp_producer_last_error(p),eop_last_error()));
  CHECK(!eop_psp_producer_finish(p,&display,&bytes) && bytes==0);
  CHECK(!memcmp(first,copy,length));
  free(copy);
  CHECK(eop_psp_producer_reset(p));

  /* SIGNAL suspension and SYNC must leave the right event and return address. */
  q[0]=op(0x0e,0x010044); q[1]=op(0x0c,5);
  q[2]=op(0x0e,0x080000); q[3]=op(0x0c,0);
  q[4]=op(0x0f,33); q[5]=op(0x0c,0);
  q[6]=op(0x0f,34); q[7]=op(0x0c,0);
  CHECK(eop_psp_producer_list(p,19,BASE,0)==EOP_PSP_PAUSED);
  CHECK(eop_psp_producer_event(p,&event)==NGE_SIGNAL && event.end_arg==5 && event.arg==0x010044);
  CHECK(eop_psp_producer_resume(p,0)==EOP_PSP_DONE);
  CHECK(eop_psp_producer_event(p,&event)==NGE_SIGNAL);
  expect_finish(p,19,34);
  q[0]=op(0x0e,0x030000); q[2]=op(0x0f,85);
  CHECK(eop_psp_producer_list(p,20,BASE,0)==EOP_PSP_PAUSED);
  CHECK(eop_psp_producer_event(p,&event)==NGE_SIGNAL);
  expect_finish(p,20,85);
  CHECK(eop_psp_producer_resume(p,0)==EOP_PSP_DONE);

  /* A third hardware CALL is ignored. The two real RETs restore OFFSET. */
  q[0]=op(0x10,0x080000); q[1]=op(0x0a,40); q[2]=op(0x08,16); q[3]=op(0x0b,0);
  q[4]=op(0x0f,55); q[5]=op(0x0c,0);
  q[10]=op(0x0a,80); q[11]=op(0x13,3); q[12]=op(0x0b,0);
  q[20]=op(0x0a,120); q[21]=op(0x0b,0);
  q[30]=op(0x0f,66); q[31]=op(0x0c,0);
  CHECK(eop_psp_producer_list(p,23,BASE,0)==EOP_PSP_DONE);
  expect_finish(p,23,55);

  /* Transfer two packed rows via the host callbacks. */
  q[0]=op(0xb2,0x1000); q[1]=op(0xb3,0x080004);
  q[2]=op(0xb4,0x2000); q[3]=op(0xb5,0x080004);
  q[4]=op(0xee,3|(1<<10)); q[5]=op(0xea,1); q[6]=op(0x0c,0);
  for(unsigned i=0;i<8;++i) q[0x1000/4+i]=0x10203040+i;
  CHECK(eop_psp_producer_list(p,24,BASE,0)==EOP_PSP_DONE);
  CHECK(m.writes==2 && !memcmp(q+0x1000/4,q+0x2000/4,32));
  const void* transfer=eop_psp_producer_finish(p,&display,&bytes);
  CHECK(transfer && !nimbus_ge_frame_validate(transfer,bytes));
  q[0]=op(0x0b,0);
  CHECK(eop_psp_producer_list(p,25,BASE,0)==EOP_PSP_ERROR);

  for (unsigned idx=0;idx<=3;++idx) {
    conditional(p,&m,-1.0f,1.0f,-1.0f,1,idx,0);
    conditional(p,&m,1.01f,0,0,1,idx,1);
    conditional(p,&m,0,-1.01f,0,1,idx,1);
    conditional(p,&m,0,0,-1.01f,1,idx,1);
    conditional(p,&m,0,0, 1.01f,0,idx,0);
  }
  /* Both curved patch types must reach the renderer with 4x4 control points. */
  CHECK(eop_psp_producer_reset(p));
  memset(&m,0,sizeof m);
  q[0]=op(0x10,0x080000);q[1]=op(0x01,VERTICES);q[2]=op(0x12,3<<7);
  q[3]=op(0x9c,0);q[4]=op(0x9d,0x040200);q[5]=op(0xd2,3);
  q[6]=op(0x05,0x404);q[7]=op(0x06,0xf0404);q[8]=op(0x0c,0);
  CHECK(eop_psp_producer_list(p,29,BASE,0)==EOP_PSP_DONE);
  const NimbusGeFrameHeader* f=eop_psp_producer_finish(p,&display,&bytes);
  CHECK(f && !nimbus_ge_frame_validate(f,bytes));
  unsigned patches=0;
  for (const NimbusGeRecord* r=nimbus_ge_first(f);r;r=nimbus_ge_next(f,r))
    if (r->kind==NGE_DRAW) {
      const NimbusGeDraw* draw=nimbus_ge_payload(r);
      CHECK(draw->vertex_count==16 && draw->kind==(patches?NGE_DRAW_SPLINE:NGE_DRAW_BEZIER));
      ++patches;
    }
  CHECK(patches==2);

  /* A display can repeat even though its field and sequence advance. */
  EopPspDisplay next = display;
  ++next.sequence;
  ++next.field;
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && !nimbus_ge_frame_validate(f,bytes) && (f->flags & NGE_FRAME_REPEAT));
  CHECK(f->field == next.field && f->frame_seq == next.sequence);
  next.address += 0x88000;
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && !(f->flags & NGE_FRAME_REPEAT));
  next.stride = 480;
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && !(f->flags & NGE_FRAME_REPEAT));
  next.format = 2;
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && !(f->flags & NGE_FRAME_REPEAT));
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && (f->flags & NGE_FRAME_REPEAT));
  q[0] = op(0x0c, 0);
  CHECK(eop_psp_producer_list(p,30,BASE,0)==EOP_PSP_DONE);
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && !(f->flags & NGE_FRAME_REPEAT));
  CHECK(eop_psp_producer_reset(p));
  f = eop_psp_producer_finish(p, &next, &bytes);
  CHECK(f && !(f->flags & NGE_FRAME_REPEAT));
  eop_psp_producer_close(p);
  eop_psp_producer_close(other);
  eop_psp_producer_close(NULL);
  printf("PSP GE producer passed %u checks\n",checks);
  return 0;
}
