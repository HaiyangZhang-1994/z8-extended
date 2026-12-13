/* Experimental telemetry, compiled only into an isolated instrumented tree. */
#pragma once
#include "z8_hil_ctrl.h"
#include "z8_subject_policy_v2_abi.h"
#define SY_TAG 0x31594641u /* AFY1 */
#define SY_BANK (3072u*1024u)
#define SY_FULL 1u
#define SY_CHECK 2u
#define SY_ACTIVE 1u
#define SY_MASK 63ull
enum { BAD_FID=1, BAD_DB=2, BAD_GRID=4, BAD_WAVE=8, BAD_INPUT=16, BAD_HISTORY=32,
       BAD_COUNT=64, BAD_SLOT=128, BAD_TIME=256, BAD_SOURCE=512 };
typedef struct {
    uint32_t used,count,rejected,full,invalid,last_fid,repeat,limit;
    uint32_t budget_stops,peak_us,pad[6];
} SyLane;
typedef struct {
    uint32_t magic,version,build,session,mode,budget_us,loss,bank_size;
    uint64_t raw;
    uint32_t pad[6];
    SyLane lanes[2];
    _Alignas(64) unsigned char bytes[];
} SyStore;
typedef struct {
    uint64_t ts;
    uint32_t fid,cost;
    z8_faceprio_state_t fp;
    z8_selection_list_t selection;
    uint32_t valid;
} SyFace;
_Static_assert(sizeof(SyFace)==3224,"A1 pre-FacePrio extension");
void sy_save_face(z8_commit_ctx_t *ctx);
typedef struct {
    uint32_t gyro,manual,override,reason,command,area,photo_area,focus;
    int32_t fw,fh,selected;
    uint32_t cache_valid;
    int16_t rect[4],xy[2];
    uint32_t present;
    z8_selection_entry_t cache;
} SySignals;
typedef struct {
    uint32_t magic,bytes,kind,ordinal,fid,db_fid,status,nparts;
    uint64_t start,ready,returned,done;
    uint32_t input_bytes,output_bytes,wave_before,wave_after,wave_read,mode,session,af_flags;
    z8_b1_wave2_mbox_t consumed;
    SySignals signals;
    z8_subject_policy_state_t policy;
    Z8AfB1State b1;
    z8_faceprio_state_t fp;
    z8_fp_a0_state_t a0;
    z8_fp_dv_mbox_t dv;
    uint32_t quarantine[16],nf[28];
    z8_commit_ctx_t ctx;
    z8_pdaf_depth_grid_t grid;
    uint32_t db_header[0x848/4];
    uint32_t bank_tail[14][2],mask[14];
    uint64_t db_time;
    _Alignas(8) unsigned char payload[];
} SyRecord;
typedef struct {
    const z8_subject_db_t *db;
    const z8_pdaf_depth_grid_t *grid;
    const volatile z8_subject_policy_state_t *pol;
    const volatile Z8AfB1State *b1;
    const volatile z8_faceprio_state_t *fp;
    const volatile void *a0,*dv,*quarantine;
    const z8_commit_ctx_t *ctx;
    const void *input;
    const volatile int16_t *rect,*xy;
    uint32_t fid;
} SyInput;
_Static_assert(sizeof(SyLane)==64 && offsetof(SyStore,bytes)==192,"lane layout");
_Static_assert(sizeof(z8_pdaf_depth_grid_t)==3716 && sizeof(z8_subject_part_t)==736,"C462 ABI");
_Static_assert(sizeof(SyRecord)==7576 && offsetof(SyRecord,grid)==1560 && offsetof(SyRecord,mask)==7508,"record alignment");
SyRecord *sy_enter(unsigned kind,const SyInput *in,const SySignals *signals);
void sy_exit(SyRecord *r,const SyInput *in,int moved);
static inline int sy_enabled(void) {
    volatile Z8HilCtrlState *h=z8_hil_state();
    return __atomic_load_n(&h->magic,__ATOMIC_ACQUIRE)==Z8_HIL_CTRL_MAGIC &&
           (__atomic_load_n(&h->sync.token,__ATOMIC_ACQUIRE)&SY_ACTIVE);
}
