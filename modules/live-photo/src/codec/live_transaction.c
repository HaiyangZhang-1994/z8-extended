/* SPDX-License-Identifier: GPL-3.0-only */
#include "live_transaction.h"
#include "mp_pack.h"
#include "au_ring.h"
#include <string.h>
#include "live_capture.h"
#include "preview_writer.h"
static const char k_top_live[4]    LIVE_HEIF_RODATA = { 'L', 'I', 'V', 'E' };
static const char k_top_dcim[4]    LIVE_HEIF_RODATA = { 'D', 'C', 'I', 'M' };
static const char k_sub_100live[8] LIVE_HEIF_RODATA = { '1', '0', '0', 'L', 'I', 'V', 'E', '_' };
static const char k_ext_jpg[5]     LIVE_HEIF_RODATA = { '.', 'J', 'P', 'G', 0 };
static const char k_ext_hif[5]     LIVE_HEIF_RODATA = { '.', 'H', 'I', 'F', 0 };
static const char k_ext_mov[5]     LIVE_HEIF_RODATA = { '.', 'M', 'O', 'V', 0 };
static int sep(char c){return c=='/' || c=='\\';}
/* <drive><sep><top><sep><sub or DCF folder><sep><stem><ext>, keeping the source separator. */
static __attribute__((noinline,minsize)) int layout(const char*source,const char*top,size_t topn,const char*sub,const char*ext,char out[128]){
 if(!source||!out)return -1;
 size_t n=0,base=0,folder=0;while(source[n]){if(n>=90)return -1;if(sep(source[n])){folder=base;base=n+1;}n++;}
 if(n-base!=12||source[base+8]!='.'||base-folder!=9||folder<6)return -1;
 for(unsigned i=0;i<8;i++){char c=source[base+i];if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'))return -1;}
 size_t drive=0;while(drive<n && !sep(source[drive]))drive++;
 if(drive==n || drive>3)return -1;
 char delimiter=source[drive];char *p=out;memcpy(p,source,drive);p+=drive;*p++=delimiter;memcpy(p,top,topn);p+=topn;*p++=delimiter;
 memcpy(p,sub?sub:source+folder,8);p+=8;*p++=delimiter;memcpy(p,source+base,8);p+=8;memcpy(p,ext,5);return 0;
}
static __attribute__((noinline,minsize)) int layout2(const char*source,const char*top,size_t topn,const char*sub,const char*e1,const char*e2,char o1[128],char o2[128]){
 if(!o1||!o2)return -1;
 return layout(source,top,topn,sub,e1,o1)||layout(source,top,topn,sub,e2,o2)?-1:0;
}
static LIVE_HEIF_SEC const char *still_ext(const char *s){
 if(s){
  size_t n=0u;while(s[n] && n<96u)n++;
  if(n>=4u && s[n-4u]=='.' &&
     ((uint8_t)s[n-3u]&~0x20u)=='H' &&
     ((uint8_t)s[n-2u]&~0x20u)=='I' &&
     ((uint8_t)s[n-1u]&~0x20u)=='F')
   return k_ext_hif;
 }
 return k_ext_jpg;
}
LIVE_HEIF_SEC
int live_paths(const char*source,char jpg[128],char mov[128]){
 return layout2(source,k_top_live,4,0,still_ext(source),k_ext_mov,jpg,mov);
}
LIVE_HEIF_SEC
int live_paths_100live(const char*source,char jpg[128],char mov[128]){
 return layout2(source,k_top_dcim,4,k_sub_100live,still_ext(source),k_ext_mov,jpg,mov);
}
__attribute__((minsize))
int live_data_paths(const char*source,char man[128],char lvp[128]){
 return layout2(source,"LIVEDATA",8,0,".MAN",".LVP",man,lvp);
}
static __attribute__((noinline,minsize)) size_t decimal(char *p,uint64_t n){char b[24];size_t i=0,j=0;do{b[i++]='0'+n%10;n/=10;}while(n);while(i)p[j++]=b[--i];return j;}
static __attribute__((noinline,minsize)) int ensure_parents(const live_file_ops*f,const char*src){
 char q[128];size_t root=0;while(src[root]&&root<sizeof(q)-1u){q[root]=src[root];root++;}
 if(src[root])return -1;
 q[root]=0;
 while(root && !sep(q[root-1]))root--;
 for(size_t i=0;i<root;i++)if(sep(q[i]) && i && !(i==2 && q[1]==':')){
  char save=q[i];q[i]=0;int er=f->ensure_dir(f->opaque,q);q[i]=save;if(er)return -1;}
 return 0;
}
#define LIVE_TX_ALIGN_IO 262144u /* exact 256 KiB (2x 128 KiB SD cluster, fits inside io[262152]) */
#define LIVE_TX_AUDIO_BUF 196608u /* exact 192 KiB (divisible by 6 B stereo24 AND 64 KiB) */
static int seek(const live_file_ops*f,int fd,uint64_t at){uint64_t actual=~at;return f->seek(f->opaque,fd,at,&actual)||actual!=at;}
typedef struct {const live_file_ops*f;int fd;uint64_t pos;int synced;} tx_fd;
static __attribute__((noinline,minsize)) int tx_readat(tx_fd*tf,uint64_t at,void*p,size_t n){
 size_t got=0;
 if(!tf->synced||at!=tf->pos){if(seek(tf->f,tf->fd,at)){tf->synced=0;return -1;}tf->pos=at;tf->synced=1;}
 if(tf->f->read(tf->f->opaque,tf->fd,p,n,&got)||got!=n){tf->synced=0;return -1;}
 tf->pos+=got;return 0;
}
static __attribute__((noinline,minsize)) int tx_writeat(tx_fd*tf,uint64_t at,const void*p,size_t n){
 size_t got=0;
 if(!tf->synced||at!=tf->pos){if(seek(tf->f,tf->fd,at)){tf->synced=0;return -1;}tf->pos=at;tf->synced=1;}
 if(tf->f->write(tf->f->opaque,tf->fd,p,n,&got)||got!=n){tf->synced=0;return -1;}
 tf->pos+=got;return 0;
}
typedef struct {tx_fd*tf;uint8_t*buf;size_t cap,fill;uint64_t base;} sink;
static __attribute__((noinline,minsize)) int sink_flush(sink*s){
 if(!s->fill)return 0;
 size_t n=s->fill;s->fill=0;
 return tx_writeat(s->tf,s->base,s->buf,n);
}
static __attribute__((noinline,minsize)) int mov_write(void*v,uint64_t at,const void*p,size_t n){
 sink*s=v;const uint8_t*src=(const uint8_t*)p;
 if(!n)return 0;
 if(!s->buf)return tx_writeat(s->tf,at,src,n);
 /* In-buffer random-access backpatch (mdat/NCDT/udta/nbox/moov headers): 0 seeks, 0 writes! */
 if(s->fill && at>=s->base && at<=s->base+s->fill && n<=(size_t)(s->base+s->fill-at)){
  live_fast_copy(s->buf+(size_t)(at-s->base),src,n);
  return 0;
 }
 /* Small forward gap (<=16B, e.g. 8B nbox header reserved before JPEG payload): keep contiguous in RAM. */
 if(s->fill && at>s->base+s->fill && at-(s->base+s->fill)<=16u &&
    (size_t)(at-s->base)+n<=s->cap){
  memset(s->buf+s->fill,0,(size_t)(at-(s->base+s->fill)));
  s->fill=(size_t)(at-s->base);
 }
 if(s->fill && at!=s->base+s->fill){if(sink_flush(s))return -1;}
 while(n){
  if(!s->fill){
   if(n>=s->cap){
    size_t blk=n-(n%s->cap);
    if(tx_writeat(s->tf,at,src,blk))return -1;
    at+=blk;src+=blk;n-=blk;continue;
   }
   s->base=at;
  }
  size_t room=s->cap-s->fill;
  size_t take=n<room?n:room;
  live_fast_copy(s->buf+s->fill,src,take);
  s->fill+=take;at+=take;src+=take;n-=take;
  if(s->fill==s->cap){if(sink_flush(s))return -1;}
 }
 return 0;
}
static int stop(const live_file_ops*f){return f->cancelled&&f->cancelled(f->opaque);}
static void yield(const live_file_ops*f){if(f->yield)f->yield(f->opaque);}
/* v37: preview pictures are appended to the MOV itself (codec/preview_writer.h). */
typedef struct {const live_file_ops*f;sink*snk;const live_still_ticket*t;} preview_sink;
static int preview_frame(void*v,uint32_t i,void*p,size_t n){preview_sink*s=v;if(stop(s->f))return -1;return s->t->preview_frame(s->t->preview_ctx,i,p,n);}
static int preview_put(void*v,uint64_t at,const void*p,size_t n){preview_sink*s=v;if(stop(s->f))return -1;return mov_write(s->snk,at,p,n);}
static void preview_yield(void*v){preview_sink*s=v;yield(s->f);}
typedef struct {const live_still_ticket*t;uint64_t at;} audio_sink;
static size_t audio_trak(void*v,uint8_t*p,size_t cap){audio_sink*s=v;return s->t->audio_trak(s->t->audio_ctx,p,cap,s->at);}
/* PCM goes into mdat after the video; on any failure the bytes stay unreferenced. */
static __attribute__((noinline,minsize)) int write_audio(live_transaction_workspace*w,const live_file_ops*f,const live_still_ticket*t,audio_sink*s,uint8_t*abuf,size_t acap){
 if(!t->audio_get||!t->audio_trak||!t->audio_frames)return -1;
 uint32_t done=0,chunk=(uint32_t)(acap/6u);
 while(done<t->audio_frames){
  uint32_t n=t->audio_frames-done<chunk?t->audio_frames-done:chunk,got=0;uint64_t at;
  if(stop(f)||t->audio_get(t->audio_ctx,done,(int16_t*)(void*)abuf,n,&got)||got!=n)return -1;
  /* Expand backwards in the staging buffer: no extra allocation. */
  for(uint32_t k=n*2u;k>0;k--){uint8_t lo=abuf[2u*(k-1)],hi=abuf[2u*(k-1)+1];
   abuf[3u*(k-1)]=0;abuf[3u*(k-1)+1]=lo;abuf[3u*(k-1)+2]=hi;}
  if(live_mov_append_raw(&w->movie,abuf,(size_t)n*6u,&at))return -1;
  if(!done)s->at=at;done+=n;yield(f);
 }
 return 0;
}
static __attribute__((noinline,minsize)) int write_manifest(
 const live_file_ops*f,int fd,uint8_t*scratch,const char*native_path,
 uint64_t native_size,const char uuid[36],unsigned volume_generation,const char*mov_path){
 tx_fd tf={f,fd,0,1};
 char *m=(char*)scratch;size_t z=0;
 const char *keys[]={"native=","\nsize=","\nuuid=","\nvolume_generation=","\nmov="};
 unsigned nk=mov_path?5u:4u;
 for(unsigned k=0;k<nk;k++){
  size_t j=0;while(keys[k][j])m[z++]=keys[k][j++];
  if(k==0){j=0;while(native_path[j])m[z++]=native_path[j++];}
  else if(k==1)z+=decimal(m+z,native_size);
  else if(k==2){for(j=0;j<36;j++)m[z++]=uuid[j];}
  else if(k==3)z+=decimal(m+z,volume_generation);
  else {j=0;while(mov_path[j])m[z++]=mov_path[j++];}
 }
 m[z++]='\n';
 return tx_writeat(&tf,0,m,z);
}
static __attribute__((noinline,minsize)) int valid_ops(const live_file_ops*f){
 return f&&f->open_read&&f->create_exclusive&&f->seek&&f->read&&f->write&&f->close&&f->remove_owned;
}
static __attribute__((noinline,minsize)) uint8_t *select_io(live_transaction_workspace*w,uint8_t*io_buf,size_t io_bytes,size_t*cap_out){
 int ext=(io_buf && io_buf!=w->io && io_bytes>=65536u);
 *cap_out=ext?(io_bytes&~(size_t)65535u):LIVE_TX_ALIGN_IO;
 return ext?io_buf:w->io;
}
static inline int is_heif_ftyp(const uint8_t *p,size_t n){
 return n>=12u && p[4]=='f' && p[5]=='t' && p[6]=='y' && p[7]=='p';
}
static LIVE_HEIF_SEC int tx_heif_readat(void *ctx,uint64_t at,void *buf,size_t len){
 return tx_readat((tx_fd *)ctx,at,buf,len);
}
/* Locate HEIF Exif TIFF: returns 1 if completely inside io[0..pn), 2 if outside prefix (via readat), -1 on error. */
static LIVE_HEIF_SEC int tx_heif_find(tx_fd *tin,uint64_t src_size,uint8_t *io,size_t pn,size_t io_cap,
 uint64_t *toff_out,size_t *tlen_out){
 if(!live_heif_locate_tiff(io,pn,src_size,0,0,0,0,toff_out,tlen_out) &&
    *toff_out<=pn && *tlen_out<=pn-(size_t)*toff_out)
  return 1;
 const uint8_t *pfx=(io_cap>=196608u && pn>=65536u)?io:0;
 size_t pfx_n=pfx?65536u:0u;
 uint8_t *scr=pfx?(io+65536u):io;
 size_t scr_n=pfx?(io_cap-65536u):io_cap;
 if(live_heif_locate_tiff(pfx,pfx_n,src_size,tx_heif_readat,tin,scr,scr_n,toff_out,tlen_out) ||
    *tlen_out>io_cap)
  return -1;
 return 2;
}
static LIVE_HEIF_SEC int tx_probe_heif(tx_fd *tin,uint64_t src_size,
 uint8_t *io,size_t pn,size_t io_cap,const char *uuid,unsigned *orient_out){
 uint64_t toff=0u;size_t tlen=0u;
 int loc=tx_heif_find(tin,src_size,io,pn,io_cap,&toff,&tlen);
 if(loc<0)return -1;
 uint8_t *tb=(loc==1)?(io+(size_t)toff):io;
 if(loc==2 && tx_readat(tin,toff,io,tlen))return -1;
 *orient_out=live_jpeg_orientation(tb,tlen);
 return (uuid && live_tiff_pair_makernote(tb,tlen,uuid))?-1:0;
}
static LIVE_HEIF_SEC int copy_file_raw(
 const live_file_ops*f,const char*src,uint64_t src_size,
 const char*dst,const char *uuid,uint8_t*io,size_t io_cap,unsigned*rm_failed){
 int in=-1,out=-1,own=0,rc=-1,post_patch=0;
 uint64_t patch_toff=0u;size_t patch_tlen=0u;
 if(f->open_read(f->opaque,src,&in))goto done;
 tx_fd tin={f,in,0,1};
 /* Refresh live file size from the opened descriptor so async HDA1 HDF/Grain
  * re-encodes (which grow or shrink DSC_xxxx.JPG) never truncate or hit EOF! */
 if(f->file_size){
  uint64_t actual_sz=0u;
  if(f->file_size(f->opaque,in,&actual_sz)==0 && actual_sz>=4u)
   src_size=actual_sz;
 }
 size_t n=src_size<io_cap?(size_t)src_size:io_cap;
 if(tx_readat(&tin,0,io,n))goto done;
 if(uuid){
  if(is_heif_ftyp(io,n)){
   int loc=tx_heif_find(&tin,src_size,io,n,io_cap,&patch_toff,&patch_tlen);
   if(loc<0)goto done;
   if(loc==1){
    if(live_tiff_pair_makernote(io+(size_t)patch_toff,patch_tlen,uuid))goto done;
   }else{
    if(tx_readat(&tin,patch_toff,io,patch_tlen) ||
       live_tiff_pair_makernote(io,patch_tlen,uuid))goto done;
    if(stop(f)){rc=-2;goto done;}
    if(tx_readat(&tin,0,io,n))goto done;
    post_patch=1;
   }
  }else if(live_jpeg_pair_prefix(io,n,uuid)){
   goto done;
  }
 }
 if(stop(f)){rc=-2;goto done;}
 if(f->create_exclusive(f->opaque,dst,&out))goto done;own=1;
 tx_fd tout={f,out,0,1};
 if(tx_writeat(&tout,0,io,n))goto done;uint64_t at=n;
 while(at<src_size){
  if(stop(f)){rc=-2;goto done;}
  n=src_size-at<io_cap?(size_t)(src_size-at):io_cap;
  if(tx_readat(&tin,at,io,n)||tx_writeat(&tout,at,io,n))goto done;
  at+=n;yield(f);
 }
 if(post_patch){
  if(stop(f)){rc=-2;goto done;}
  if(tx_readat(&tin,patch_toff,io,patch_tlen) ||
     live_tiff_pair_makernote(io,patch_tlen,uuid) ||
     tx_writeat(&tout,patch_toff,io,patch_tlen))goto done;
 }
 int r=f->close(f->opaque,in);in=-1;if(r)goto done;
 r=f->close(f->opaque,out);out=-1;if(r)goto done;
 rc=0;
 done:
 if(in>=0&&f->close(f->opaque,in))rc=-1;
 if(out>=0&&f->close(f->opaque,out))rc=-1;
 if(rc&&own&&f->remove_owned(f->opaque,dst)&&rm_failed)*rm_failed=1u;
 return rc;
}
#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST)
#define LIVE_MP_OWN_SEC  __attribute__((section(".face_ux.text.mp"), noinline, minsize))
#define LIVE_MP_TX_SEC   __attribute__((section(".menu_aux.mp"), noinline, minsize))
#define LIVE_MP_TWIN_SEC __attribute__((section(".reserve_font_a"), noinline, minsize))
extern uint32_t ext_cfg_get_live_format(void);
static unsigned live_mp_get_format(void){ return ext_cfg_get_live_format(); }
static void live_mp_bump_pb_seq(void){
 __atomic_fetch_add((volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b060), 1u, __ATOMIC_RELEASE);
}
#else
#define LIVE_MP_OWN_SEC
#define LIVE_MP_TX_SEC
#define LIVE_MP_TWIN_SEC __attribute__((minsize))
static unsigned g_live_mp_host_format = 0u;
void live_mp_set_host_format(unsigned fmt){ g_live_mp_host_format = (fmt <= 2u) ? fmt : 0u; }
static unsigned live_mp_get_format(void){ return g_live_mp_host_format; }
static void live_mp_bump_pb_seq(void){}
#endif

static int mp_ends_with_jpg(const char *p, size_t *len_out){
 size_t n=0u;
 if(!p)return 0;
 while(n<120u && p[n])n++;
 if(len_out)*len_out=n;
 return n>=5u && n<120u && memcmp(p+n-4u,".JPG",5)==0;
}

/* Verify that dst's transaction manifest on card owns (src, uuid) before unlinking MOV. */
static LIVE_MP_OWN_SEC int mp_manifest_owns(const live_file_ops *f, const char *src,
                                          const char *dst, const char *uuid, uint8_t *io){
 char man[128], lvp[128], man_src[128], exp_jpg[128], exp_mov[128];
 size_t sn=0u, dn=0u;
 if(!mp_ends_with_jpg(src,&sn) || !mp_ends_with_jpg(dst,&dn) || !uuid)return 0;
 size_t d0=0u;while(src[d0]&&!sep(src[d0]))d0++;
 size_t d1=0u;while(dst[d1]&&!sep(dst[d1]))d1++;
 if(!d0 || d0!=d1)return 0;
 int is_100live=(dn>=17u && memcmp(dst+d1+1u,"DCIM",4)==0 && sep(dst[d1+5u]) &&
                 memcmp(dst+d1+6u,"100LIVE_",8)==0 && sep(dst[d1+14u]));
 if(!is_100live && memcmp(src,dst,d0)!=0)return 0;
 memcpy(man_src,src,sn+1u);
 memcpy(man_src,dst,d0);
 if((is_100live?live_paths_100live(man_src,exp_jpg,exp_mov):live_paths(man_src,exp_jpg,exp_mov)) ||
    memcmp(exp_jpg,dst,dn+1u)!=0 || live_data_paths(man_src,man,lvp))return 0;
 int fd=-1;uint64_t sz=0u;size_t got=0u;
 if(f->open_read(f->opaque,man,&fd))return 0;
 int ok=(!f->file_size || (!f->file_size(f->opaque,fd,&sz) && sz>0u && sz<=256u)) &&
        !f->read(f->opaque,fd,io,sz?(size_t)sz:256u,&got) && got>0u && got<=256u;
 if(f->close(f->opaque,fd) || !ok)return 0;
 /* Require exact "uuid=<36>" and "native=<matching stem>" lines in the manifest. */
 int has_uuid=0, has_native=0;
 size_t stem_len=sn-4u;
 for(size_t i=0u;i<got;){
  size_t e=i;while(e<got && io[e]!='\n')e++;
  size_t l=e-i;
  if(l==41u && memcmp(io+i,"uuid=",5)==0 && memcmp(io+i+5u,uuid,36)==0)has_uuid=1;
  if(l==7u+sn && memcmp(io+i,"native=",7)==0 && memcmp(io+i+7u,man_src,stem_len)==0){
   const uint8_t *ext=io+i+7u+stem_len;
   if(memcmp(ext,".JPG",4)==0 || (is_100live && memcmp(ext,".NEF",4)==0))has_native=1;
  }
  i=(e<got)?e+1u:got;
 }
 return has_uuid && has_native;
}

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST)
#define LIVE_MP_SLICE_SEC __attribute__((section(".face_ux_p0"), noinline, minsize))
#else
#define LIVE_MP_SLICE_SEC
#endif
/* Extract [off, off + len) from an existing file (e.g. baked primary JPG tail) into dst. */
static LIVE_MP_SLICE_SEC int copy_slice_raw(const live_file_ops *f, const char *src,
                                           uint64_t off, uint64_t len, const char *dst,
                                           uint8_t *io, size_t io_cap, unsigned *rm_failed){
 int in=-1,out=-1,own=0,rc=-1;
 if(f->open_read(f->opaque,src,&in))goto done;
 tx_fd tin={f,in,0,0};
 if(stop(f)){rc=-2;goto done;}
 if(f->create_exclusive(f->opaque,dst,&out))goto done;own=1;
 tx_fd tout={f,out,0,1};
 uint64_t done_b=0u;
 while(done_b<len){
  if(stop(f)){rc=-2;goto done;}
  size_t n=(len-done_b)<io_cap?(size_t)(len-done_b):io_cap;
  if(tx_readat(&tin,off+done_b,io,n)||tx_writeat(&tout,done_b,io,n))goto done;
  done_b+=n;yield(f);
 }
 int r=f->close(f->opaque,in);in=-1;if(r)goto done;
 r=f->close(f->opaque,out);out=-1;if(r)goto done;
 rc=0;
 done:
 if(in>=0&&f->close(f->opaque,in))rc=-1;
 if(out>=0&&f->close(f->opaque,out))rc=-1;
 if(rc&&own&&f->remove_owned(f->opaque,dst)&&rm_failed)*rm_failed=1u;
 return rc;
}

static LIVE_MP_TX_SEC int mp_export_jpg(const live_file_ops *f, const char *src, uint64_t src_size,
                                       const char *dst, const char *uuid, uint8_t *io,
                                       size_t io_cap, unsigned *rm_failed){
 unsigned fmt=live_mp_get_format();
 size_t n=0u;
 if(!fmt || fmt>2u || !uuid || !mp_ends_with_jpg(dst,&n) || io_cap<262144u)
  return copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
 /* Refresh live src_size in case async HDA1 HDF/Grain re-encoded the JPEG. */
 uint64_t pack_size=src_size;
 if(f->file_size){
  int sfd=-1;uint64_t actual_sz=0u;
  if(!f->open_read(f->opaque,src,&sfd)){
   if(!f->file_size(f->opaque,sfd,&actual_sz) && actual_sz>=131072u)pack_size=actual_sz;
   (void)f->close(f->opaque,sfd);
  }
 }
 char mov[128], alt[128];
 memcpy(mov,dst,n-4u);memcpy(mov+n-4u,".MOV",5);
 if(fmt==2u){
  memcpy(alt,dst,n-4u);memcpy(alt+n-4u,"_MP.JPG",8);
  int rc=mp_pack_keep_sources(f,src,pack_size,mov,alt,uuid,io,io_cap,rm_failed);
  if(rc==-2)return -2;
  int have_alt=(rc==0);
  /* If Motion Photo packing failed for any non-cancel reason, fall back cleanly to Apple Live Photo. */
  rc=copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
  if(rc && have_alt && f->remove_owned(f->opaque,alt) && rm_failed)*rm_failed=1u;
  return rc;
 }
 /* fmt == 1: Android Motion Photo single-file.
  * On ANY non-cancel failure (manifest/pack/readback/MOV unlink), roll back to Apple Live Photo! */
 if(!mp_manifest_owns(f,src,dst,uuid,io))
  return copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
 uint64_t mov_sz=0u;
 {
  int mfd=-1;
  if(f->open_read(f->opaque,mov,&mfd))
   return copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
  int ok=(!f->file_size || !f->file_size(f->opaque,mfd,&mov_sz));
  if(f->close(f->opaque,mfd) || !ok || !mov_sz)
   return copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
 }
 int rc=mp_pack_keep_sources(f,src,pack_size,mov,dst,uuid,io,io_cap,rm_failed);
 if(rc==-2)return -2;
 if(rc)return copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
 if(stop(f)){
  if(f->remove_owned(f->opaque,dst) && rm_failed)*rm_failed=1u;
  return -2;
 }
 int ok=mp_manifest_owns(f,src,dst,uuid,io);
 if(ok){
  /* Re-open the exact MOV path after all closes and re-verify its UUID + size before unlinking. */
  int mfd=-1;uint64_t s2=0u;unsigned ts=0u;
  ok=!f->open_read(f->opaque,mov,&mfd) && f->file_size && !f->file_size(f->opaque,mfd,&s2) &&
     s2==mov_sz && !mp_check_mov_slice(f,mfd,io,uuid,0u,mov_sz,&ts);
  if(mfd>=0 && f->close(f->opaque,mfd))ok=0;
 }
 if(!ok || f->remove_owned(f->opaque,mov)){
  /* Roll back the Android-packed dst and fall back to a clean Apple Live Photo (dst + existing mov). */
  if(f->remove_owned(f->opaque,dst)){
   if(rm_failed)*rm_failed=1u;
   return -1;
  }
  return copy_file_raw(f,src,src_size,dst,uuid,io,io_cap,rm_failed);
 }
 live_mp_bump_pb_seq();
 return 0;
}

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(LIVE_HOST_TEST)
__attribute__((section(".ext_menu"),noinline,minsize))
#endif
int live_pair_copy_jpg_buf(const live_file_ops*f,
 const char*src_jpg,uint64_t src_size,const char*dst_jpg,const char uuid[36],
 uint8_t*io_buf,size_t io_bytes){
 if(!valid_ops(f)||!src_jpg||!dst_jpg||!uuid||src_size<4||!io_buf||io_bytes<65536u)return -1;
 if(stop(f))return -2;
 if(f->ensure_dir&&ensure_parents(f,dst_jpg))return -1;
 size_t io_cap=io_bytes&~(size_t)65535u;
 return mp_export_jpg(f,src_jpg,src_size,dst_jpg,uuid,io_buf,io_cap,0);
}
__attribute__((minsize))
int live_pair_copy_jpg(live_transaction_workspace*w,const live_file_ops*f,
 const char*src_jpg,uint64_t src_size,const char*dst_jpg,const char uuid[36],
 uint8_t*io_buf,size_t io_bytes){
 if(!w)return -1;
 size_t io_cap=0;uint8_t *io=select_io(w,io_buf,io_bytes,&io_cap);
 return live_pair_copy_jpg_buf(f,src_jpg,src_size,dst_jpg,uuid,io,io_cap);
}
static __attribute__((minsize)) int write_pair(live_transaction_workspace*w,const live_file_ops*f,const live_still_ticket*t,const live_input_frame*frames,unsigned count,uint32_t last,void*p,void*s,unsigned*cleanup,const live_input_au *aus,unsigned width,unsigned height){
 char jpg[128],mov[128],manifest[128],prev[128];int in=-1,video=-1,mf=-1,ownmov=0,ownmf=0,encoding=0,rc=-1;sink sink_;
 if(cleanup)*cleanup=0;
 if(!w||!valid_ops(f)||!t||(!frames&&!aus)||!count||count>LIVE_MAX_FRAMES||!last||!cleanup||!t->closed_and_registered||!t->native_path||(t->use_100live?live_paths_100live(t->native_path,jpg,mov):live_paths(t->native_path,jpg,mov)))return -1;
 if(stop(f))return -2;
 if(!f->ensure_dir||live_data_paths(t->native_path,manifest,prev))return -1;
 /* Select cluster-aligned I/O staging buffer: external 512 KiB (idle i420) or exact 256 KiB slice of w->io. */
 size_t io_cap=0;uint8_t *io=select_io(w,t->io_buf,t->io_bytes,&io_cap);
 int ext_io=(io!=w->io);
 /* Parents of both file sets: LIVE/100LIVE_ and LIVEDATA. */
 if(ensure_parents(f,jpg)||ensure_parents(f,manifest))goto done;
 unsigned orient=1;
 /* Phase 1 (<1 ms): probe orientation (JPEG APP1 Exif or raw .NEF TIFF) before creating
  * .MOV; when has_jpeg, also validate MakerNote slot in first 128 KiB. */
 if(t->has_jpeg || t->native_size>=8u){
  int orr=(t->native_size<4u)||f->open_read(f->opaque,t->native_path,&in);
  if(orr){if(t->has_jpeg)goto done;}
  else {
   tx_fd tin={f,in,0,1};
   size_t pcap=t->has_jpeg?131072u:32768u;
   if(pcap>io_cap)pcap=io_cap;
   size_t pn=t->native_size<pcap?(size_t)t->native_size:pcap;
   int rrc=tx_readat(&tin,0,io,pn);
   if(!rrc){
    if(is_heif_ftyp(io,pn)){
     if(tx_probe_heif(&tin,t->native_size,io,pn,io_cap,t->has_jpeg?t->uuid:0,&orient))rrc=-1;
    }else{
     orient=live_jpeg_orientation(io,pn);
     if(t->has_jpeg && live_jpeg_pair_prefix(io,pn,t->uuid))rrc=-1;
    }
   }
   int cr=f->close(f->opaque,in);in=-1;
   if(t->has_jpeg && (rrc||cr))goto done;
  }
 }
 if(t->orient_out)*t->orient_out=orient;
 if(stop(f)){rc=-2;goto done;}
 if((!aus && live_encoder_init(&w->encoder,p,s,width,height))||f->create_exclusive(f->opaque,mov,&video))goto done;ownmov=1;
 tx_fd tvid={f,video,0,1};
 sink_=(sink){&tvid,io,io_cap,0,0};
 if(live_mov_begin_codec(&w->movie,mov_write,&sink_,width,height,(live_codec_type)live_encoder_codec()))goto done;
 w->movie.orient=orient;
 encoding=1;if(f->encode_event)f->encode_event(f->opaque,0);
 for(unsigned i=0;i<count;i++){const uint8_t*au;size_t n;if(stop(f)){rc=-2;goto done;}uint64_t pts;if(aus){au=aus[i].annexb;n=aus[i].bytes;pts=aus[i].pts_us;}else{if(live_encoder_frame(&w->encoder,frames[i].i420,&au,&n))goto done;pts=frames[i].pts_us;}if(live_mov_add(&w->movie,au,n,pts))goto done;if(f->encode_event)f->encode_event(f->opaque,1);if((i&15u)==15u)yield(f);}
 /* V71.7-r13: event 3 signals video AUs finished so continuous ring can unpin immediately. */
 if(f->encode_event)f->encode_event(f->opaque,3);
 if(stop(f)){rc=-2;goto done;}
 /* Keep sink_ active across audio when ext_io gives disjoint w->io scratch; else flush around in-place audio expand. */
 audio_sink as={t,0};int audio=0;
 if(t->audio_frames){
  if(ext_io){
   audio=!write_audio(w,f,t,&as,w->io,LIVE_TX_AUDIO_BUF);
  }else{
   if(sink_flush(&sink_))goto done;
   sink_.buf=0;
   audio=!write_audio(w,f,t,&as,w->io,LIVE_TX_AUDIO_BUF);
   sink_.buf=io;
  }
 }
 if(w->movie.failed)goto done; /* a failed raw write leaves the MOV unusable */
 if(stop(f)){rc=-2;goto done;}
 /* Keep timed Apple metadata last: the native parser carries its track kind
  * until the next trak. A following udta after an audio-less meta trak is rejected. */
 if(t->preview_frame){if(live_mov_finish_prefix(&w->movie,t->press_us,last,t->uuid,audio?audio_trak:0,&as))goto done;}
 else if(live_mov_finish_with(&w->movie,t->press_us,last,t->uuid,audio?audio_trak:0,&as))goto done;
 /* Four current-clip JPEGs and a small factual NCTG are streamed after the
  * small moov tables, then the moov length is extended. Buffered via sink_ so
  * all 7 nbox backpatches and the moov size backpatch coalesce in RAM! */
 if(t->preview_frame){
  unsigned norm_o=(orient>=1u && orient<=8u)?orient:1u;
  if(t->pre_udta && t->pre_udta_bytes &&
     (t->pre_udta_orient?t->pre_udta_orient:1u)==norm_o &&
     !live_nikon_metadata_patch(t->pre_udta,t->pre_udta_bytes,w->movie.count,(uint8_t)(audio?1u:0u))){
   uint64_t ne=w->movie.pos+t->pre_udta_bytes;
   if(mov_write(&sink_,w->movie.pos,t->pre_udta,t->pre_udta_bytes)||
      live_mov_extend_moov(&w->movie,ne))goto done;
  }else{
   if(!t->preview_scratch)goto done;
   uint8_t jio_small[4096];
   uint8_t *jio=ext_io?w->io:jio_small;
   size_t jio_cap=ext_io?LIVE_TX_ALIGN_IO:sizeof(jio_small);
   preview_sink ns={f,&sink_,t};LivePreviewWriter nw={&ns,preview_frame,preview_put,preview_yield};uint64_t ne=0;
   LiveNikonFacts facts={width,height,w->movie.count,LIVE_W5_FPS_NUM,LIVE_W5_FPS_DEN,
      w->movie.codec==LIVE_CODEC_HEVC?3u:2u,audio?1u:0u,(uint16_t)orient};
   int prc=live_nikon_metadata_write(&nw,t->preview_scratch,LIVE_PREVIEW_FRAME_BYTES,jio,jio_cap,
      w->movie.pos,&ne,&facts);
   if(stop(f)){rc=-2;goto done;}
   if(prc||live_mov_extend_moov(&w->movie,ne))goto done;
  }
 }
 if(sink_flush(&sink_))goto done;
 if(f->encode_event)f->encode_event(f->opaque,11);
 uint64_t mov_end=w->movie.pos;
 int r=f->close(f->opaque,video);video=-1;if(r)goto done;
 if(t->mov_bytes_out)*t->mov_bytes_out=mov_end;
 if(stop(f)){rc=-2;goto done;}
 if(f->create_exclusive(f->opaque,manifest,&mf))goto done;ownmf=1;
 if(write_manifest(f,mf,w->io,t->native_path,t->native_size,t->uuid,t->volume_generation,t->use_100live?mov:0))goto done;
 r=f->close(f->opaque,mf);mf=-1;if(r)goto done;
 /* V71.7-r18: Commit .MOV + .MAN permanently BEFORE emitting event 13 (pb_worker badge).
  * If Phase 4 (optional Apple-export LIVE JPG copy) is cancelled (e.g. user enters Play ->
  * Wave5 crumb_pad==2, auto screen-off, or Live OFF), ONLY the partial LIVE JPG is removed;
  * the already-visible playable .MOV and .MAN are NEVER deleted! */
 ownmov=0;ownmf=0;
 if(f->encode_event)f->encode_event(f->opaque,13);
 /* Phase 4: Paired JPG export (Apple copy / Android Motion Photo / Dual; skipped when defer_pair_copy=1). */
 if(t->has_jpeg && !t->defer_pair_copy){
  if(stop(f)){rc=-2;goto done;}
  unsigned rmf=0;
  rc=mp_export_jpg(f,t->native_path,t->native_size,jpg,t->uuid,io,io_cap,&rmf);
  if(rmf)*cleanup|=1u;
  if(rc)goto done;
  if(f->encode_event)f->encode_event(f->opaque,10);
 }
 rc=0;
 done:
 if(encoding&&f->encode_event)f->encode_event(f->opaque,2);
 if(in>=0&&f->close(f->opaque,in))rc=-1;
 if(video>=0&&f->close(f->opaque,video))rc=-1;
 if(mf>=0&&f->close(f->opaque,mf))rc=-1;
 if(rc){if(ownmf&&f->remove_owned(f->opaque,manifest))*cleanup|=4;if(ownmov&&f->remove_owned(f->opaque,mov))*cleanup|=2;}
 return rc;
}

/* Backup / second-card copy: the same Live set for the native JPG on the other card.
 * LIVE JPG is rebuilt from THAT card's native JPG (JPEG+JPEG slot roles may differ in
 * size), the MOV is copied from the first card, the manifest names the twin. */
static size_t drive_len(const char*p){size_t i=0;while(p[i]&&!sep(p[i]))i++;return p[i]?i:0;}
static int differ(const char*a,const char*b){while(*a&&*a==*b){a++;b++;}return *a!=*b;}
LIVE_MP_TWIN_SEC
int live_write_twin_io(live_transaction_workspace*w,const live_file_ops*f,const char*source_native,uint64_t mov_size,
 const char*twin_native,uint64_t twin_size,const char uuid[36],unsigned volume_generation,
 uint8_t*io_buf,size_t io_bytes,unsigned*cleanup){
 char sjpg[128],smov[128],tjpg[128],tmov[128],tman[128],tlvp[128],talt[128];int out=-1,ownjpg=0,ownmov=0,ownmf=0,ownalt=0,rc=-1;
 if(cleanup)*cleanup=0;
 if(!w||!valid_ops(f)||!source_native||!twin_native||!uuid||!cleanup||!f->ensure_dir)return -1;
 if(live_paths(source_native,sjpg,smov)||live_paths(twin_native,tjpg,tmov)||live_data_paths(twin_native,tman,tlvp))return -1;
 size_t a=drive_len(sjpg),b=drive_len(tjpg);
 if(!a||a!=b||!memcmp(sjpg,tjpg,a)||differ(sjpg+a,tjpg+b))return -1;  /* same names, other volume only */
 if(twin_size<4||mov_size<8)return -1;
 if(stop(f))return -2;
 if(ensure_parents(f,tjpg)||ensure_parents(f,tman))return -1;
 size_t io_cap=0;uint8_t *io=select_io(w,io_buf,io_bytes,&io_cap);
 /* Motion Photo twin support: detect if primary sjpg already absorbed smov (survives menu switch while queued). */
 unsigned fmt=live_mp_get_format();
 int primary_baked=0;
 uint64_t primary_mov_off=0u;
 size_t tjpg_n=0u;
 if(mp_ends_with_jpg(tjpg,&tjpg_n) && io_cap>=262144u && f->file_size){
  int pfd=-1;uint64_t psz=0u;unsigned pts=0u;
  if(!f->open_read(f->opaque,sjpg,&pfd)){
   if(!f->file_size(f->opaque,pfd,&psz) && psz>mov_size+131072u &&
      !mp_check_mov_slice(f,pfd,io,uuid,psz-mov_size,mov_size,&pts)){
    primary_baked=1;
    primary_mov_off=psz-mov_size;
   }
   if(f->close(f->opaque,pfd))return -1;
   if(primary_baked)fmt=1u;
  }
 }
 if(fmt==1u && mp_ends_with_jpg(tjpg,&tjpg_n) && io_cap>=262144u){
  unsigned rmf=0;
  rc=mp_pack_from_tail(f,twin_native,twin_size,primary_baked?sjpg:smov,
                       primary_baked?mov_size:0u,tjpg,uuid,io,io_cap,&rmf);
  if(rmf)*cleanup|=1u;
  if(rc==-2)goto done;
  if(!rc){
   ownjpg=1;rc=-1;
   if(stop(f)){rc=-2;goto done;}
   if(f->create_exclusive(f->opaque,tman,&out))goto done;ownmf=1;
   if(write_manifest(f,out,w->io,twin_native,twin_size,uuid,volume_generation,0))goto done;
   int r=f->close(f->opaque,out);out=-1;if(r)goto done;
   ownjpg=0;ownmf=0;
   if(f->encode_event)f->encode_event(f->opaque,13);
   return 0;
  }
  /* Android twin packing failed (non-cancel): fall through to Apple Live Photo (tjpg + tmov + tman)! */
  rc=-1;
 }
 if(fmt==2u && mp_ends_with_jpg(tjpg,&tjpg_n) && io_cap>=262144u){
  memcpy(talt,tjpg,tjpg_n-4u);memcpy(talt+tjpg_n-4u,"_MP.JPG",8);
  unsigned rmf=0;
  rc=mp_pack_keep_sources(f,twin_native,twin_size,smov,talt,uuid,io,io_cap,&rmf);
  if(rmf)*cleanup|=1u;
  if(rc==-2)goto done;
  if(!rc)ownalt=1;
  /* If _MP.JPG failed (non-cancel), fall through to Apple Live Photo (tjpg + tmov + tman). */
  rc=-1;
 }
 /* 1. importable JPG of the twin, with the same pairing identity as the MOV */
 unsigned rmf=0;
 rc=copy_file_raw(f,twin_native,twin_size,tjpg,uuid,io,io_cap,&rmf);
 if(rmf)*cleanup|=1u;
 if(rc)goto done;
 ownjpg=1;rc=-1;
 /* 2. MOV, byte copy (from standalone smov, or extracted from baked primary sjpg tail on Android fallback) */
 if(stop(f)){rc=-2;goto done;}
 rmf=0;
 rc=primary_baked?copy_slice_raw(f,sjpg,primary_mov_off,mov_size,tmov,io,io_cap,&rmf)
                 :copy_file_raw(f,smov,mov_size,tmov,0,io,io_cap,&rmf);
 if(rmf)*cleanup|=2u;
 if(rc)goto done;
 ownmov=1;rc=-1;
 /* 3. manifest naming the twin, written last as in write_pair */
 if(stop(f)){rc=-2;goto done;}
 if(f->create_exclusive(f->opaque,tman,&out))goto done;ownmf=1;
 if(write_manifest(f,out,w->io,twin_native,twin_size,uuid,volume_generation,0))goto done;
 int r=f->close(f->opaque,out);out=-1;if(r)goto done;
 ownjpg=0;ownmov=0;ownmf=0;ownalt=0;
 if(f->encode_event)f->encode_event(f->opaque,13);
 rc=0;
 done:
 if(out>=0&&f->close(f->opaque,out))rc=-1;
 if(rc){if(ownmf&&f->remove_owned(f->opaque,tman))*cleanup|=4;if(ownjpg&&f->remove_owned(f->opaque,tjpg))*cleanup|=1;if(ownalt&&f->remove_owned(f->opaque,talt))*cleanup|=1;if(ownmov&&f->remove_owned(f->opaque,tmov))*cleanup|=2;}
 return rc;
}
int live_write_twin(live_transaction_workspace*w,const live_file_ops*f,const char*source_native,uint64_t mov_size,
 const char*twin_native,uint64_t twin_size,const char uuid[36],unsigned volume_generation,unsigned*cleanup){
 return live_write_twin_io(w,f,source_native,mov_size,twin_native,twin_size,uuid,volume_generation,0,0,cleanup);
}
int live_write_pair(live_transaction_workspace*w,const live_file_ops*f,
 const live_still_ticket*t,const live_input_frame*frames,unsigned count,
 uint32_t last,void*p,void*s,unsigned*cleanup) {
 return write_pair(w,f,t,frames,count,last,p,s,cleanup,0,LA_WIDTH,LA_HEIGHT);
}
int live_write_pair_aus(live_transaction_workspace*w,const live_file_ops*f,
 const live_still_ticket*t,const live_input_au*aus,unsigned count,unsigned width,
 unsigned height,uint32_t last,unsigned*cleanup) {
 return write_pair(w,f,t,0,count,last,0,0,cleanup,aus,width,height);
}
