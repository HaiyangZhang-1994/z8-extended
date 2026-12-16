/* SPDX-License-Identifier: GPL-3.0-only */
#include "au_ring.h"
#include <string.h>
typedef uint64_t __attribute__((may_alias)) au_u64a;
/* Strictly-aligned 64-bit copy (works at full 8-byte width even when d and s
 * differ mod 8, avoiding the stock 1-byte-at-a-time memcpy under -fno-builtin). */
void live_fast_copy(uint8_t *d,const uint8_t *s,size_t n) {
#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
 if(n>=16u){
  while((uintptr_t)d&7u){*d++=*s++;n--;}
  unsigned off=(unsigned)((uintptr_t)s&7u);
  if(!off){
   au_u64a *dw=(au_u64a *)(void *)d;const au_u64a *sw=(const au_u64a *)(const void *)s;
   size_t q=n>>3;for(size_t i=0;i<q;i++)dw[i]=sw[i];
   d+=q<<3;s+=q<<3;n&=7u;
  }else if(n>=16u){
   unsigned k=8u-off,shl=k*8u,shr=off*8u;uint64_t carry=0;
   for(unsigned i=0;i<k;i++)carry|=(uint64_t)s[i]<<(i*8u);
   s+=k;
   while(n>=16u){
    uint64_t cur=*(const au_u64a *)(const void *)s;
    *(au_u64a *)(void *)d=carry|(cur<<shl);
    carry=cur>>shr;d+=8;s+=8;n-=8;
   }
   for(unsigned i=0;i<k;i++)d[i]=(uint8_t)(carry>>(i*8u));
   d+=k;n-=k;
  }
 }
#endif
 while(n--)*d++=*s++;
}
__attribute__((minsize))
void au_ring_init(struct au_ring *r,uint8_t *data,uint32_t capacity) {
 *r=(struct au_ring){0};r->data=data;r->capacity=capacity;
}
static void pop(struct au_ring *r) {
 r->used-=r->entries[r->head].size;r->head=(r->head+1)%AU_RING_SLOTS;r->count--;
}
__attribute__((minsize))
int au_ring_push(struct au_ring *r,const uint8_t *data,uint32_t n,uint64_t pts,unsigned idr) {
 if(!r || !r->data || !data || !n || n>r->capacity || (r->count && pts<=r->entries[(r->head+r->count-1)%AU_RING_SLOTS].pts))return -1;
 while(r->count && (r->capacity-r->used<n || r->count==AU_RING_SLOTS))pop(r);
 uint32_t offset=r->write;
 uint32_t first=n<r->capacity-r->write?n:r->capacity-r->write;
 live_fast_copy(r->data+r->write,data,first);live_fast_copy(r->data,data+first,n-first);r->write=(r->write+n)%r->capacity;
 r->entries[(r->head+r->count)%AU_RING_SLOTS]=(struct au_entry){pts,offset,n,!!idr};r->count++;r->used+=n;return 0;
}
__attribute__((minsize))
int au_ring_find_start(const struct au_ring *r,uint64_t target,unsigned *index) {
 if(!r||!index)return -1;
 int found=0;
 for(unsigned i=0;i<r->count;i++){const struct au_entry *e=&r->entries[(r->head+i)%AU_RING_SLOTS];if(e->pts>target)break;if(e->idr){*index=i;found=1;}}
 return found?0:-1;
}
__attribute__((minsize))
int au_ring_copy(const struct au_ring *r,unsigned index,uint8_t *dst,uint32_t capacity) {
 if(!r||!dst||index>=r->count)return -1;
 const struct au_entry *e=&r->entries[(r->head+index)%AU_RING_SLOTS];if(capacity<e->size)return -1;
 uint32_t first=e->size<r->capacity-e->offset?e->size:r->capacity-e->offset;
 live_fast_copy(dst,r->data+e->offset,first);live_fast_copy(dst+first,r->data,e->size-first);return (int)e->size;
}
__attribute__((minsize))
void cont_ring_init(struct live_cont_ring *r,uint8_t *data,uint32_t capacity) {
 if(!r)return;
 r->data=data;r->capacity=capacity;r->count=0;r->write_pos=0;r->used_bytes=0;
 __atomic_store_n(&r->base_seq,0u,__ATOMIC_RELEASE);
 __atomic_store_n(&r->next_seq,0u,__ATOMIC_RELEASE);
 __atomic_store_n(&r->evict_seq,0u,__ATOMIC_RELEASE);
 __atomic_store_n(&r->mux_pin_seq,UINT64_MAX,__ATOMIC_RELEASE);
}
__attribute__((minsize))
int cont_ring_push(struct live_cont_ring *r,const uint8_t *data,uint32_t n,uint64_t pts,unsigned idr) {
 if(!r||!r->data||!data||!n||n>r->capacity)return -1;
 if(r->count && pts<=r->entries[(r->next_seq-1u)&(LIVE_CONT_AU_SLOTS-1u)].pts)return -1;
 uint32_t need=(r->count==LIVE_CONT_AU_SLOTS)?1u:0u;
 uint32_t pos=r->count?r->write_pos:0u;
 if(r->count) {
  int wrap=(pos+n>r->capacity);
  if(wrap) {
   while(need<r->count && r->entries[(r->base_seq+need)&(LIVE_CONT_AU_SLOTS-1u)].offset>=pos)need++;
   pos=0u;
  }
  while(need<r->count) {
   uint32_t o=r->entries[(r->base_seq+need)&(LIVE_CONT_AU_SLOTS-1u)].offset;
   if(o<pos || o>=pos+n)break;
   need++;
  }
 }
 if(need) {
  uint64_t new_base=r->base_seq+need;
  __atomic_store_n(&r->evict_seq,new_base,__ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if(new_base>__atomic_load_n(&r->mux_pin_seq,__ATOMIC_ACQUIRE)) {
   __atomic_store_n(&r->evict_seq,r->base_seq,__ATOMIC_RELEASE);
   return -2;
  }
  for(uint32_t k=0;k<need;k++)
   r->used_bytes-=r->entries[(r->base_seq+k)&(LIVE_CONT_AU_SLOTS-1u)].size;
  __atomic_store_n(&r->base_seq,new_base,__ATOMIC_RELEASE);
  r->count-=need;
 }
 live_fast_copy(r->data+pos,data,n);
 r->entries[r->next_seq&(LIVE_CONT_AU_SLOTS-1u)]=(struct au_entry){pts,pos,n,!!idr};
 r->write_pos=pos+n;r->used_bytes+=n;r->count++;
 __atomic_store_n(&r->next_seq,r->next_seq+1u,__ATOMIC_RELEASE);
 return 0;
}
__attribute__((minsize))
int cont_ring_find_idr(const struct live_cont_ring *r,uint64_t max_pts,int earliest,uint64_t *seq_out) {
 if(!r||!seq_out)return -1;
 int found=0;
 for(uint32_t i=0;i<r->count;i++) {
  uint64_t seq=r->base_seq+i;
  const struct au_entry *e=&r->entries[seq&(LIVE_CONT_AU_SLOTS-1u)];
  if(e->pts>max_pts)break;
  if(e->idr){*seq_out=seq;found=1;if(earliest)break;}
 }
 return found?0:-1;
}
__attribute__((minsize))
void cont_ring_headroom(const struct live_cont_ring *r,uint64_t oldest_pin_seq,uint32_t *bytes_out,uint32_t *slots_out) {
 if(!r||!r->data||!r->capacity){*bytes_out=0;*slots_out=0;return;}
 if(oldest_pin_seq==UINT64_MAX||!r->count){*bytes_out=r->capacity;*slots_out=LIVE_CONT_AU_SLOTS;return;}
 if(oldest_pin_seq<r->base_seq||oldest_pin_seq>=r->next_seq){*bytes_out=0;*slots_out=0;return;}
 uint32_t pin_off=r->entries[oldest_pin_seq&(LIVE_CONT_AU_SLOTS-1u)].offset;
 uint32_t wp=r->write_pos;
 *bytes_out=(wp>pin_off)?((r->capacity-wp)+pin_off):(pin_off-wp);
 uint64_t span=r->next_seq-oldest_pin_seq;
 *slots_out=(span<LIVE_CONT_AU_SLOTS)?(uint32_t)(LIVE_CONT_AU_SLOTS-span):0u;
}
