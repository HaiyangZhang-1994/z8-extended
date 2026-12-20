/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 EXPEED 7 CEVA-XM6 DSP — 256-bit VPU SIMD Ricoh Optical HDF v2 (Core 0 Slot 41)
 *
 * opt2: Full VLIW dual-VPU + LVPU + dual-LS0/LS1 software-pipelined architecture:
 *   - 3-micro-pass zero-branch Stage 3 fusion (knot16+sk -> cold tile shoulder -> CLZ)
 *     eliminating all in-loop calls, vector spills, and PCU.nop latency bubbles
 *   - Precomputed Q15 fx15_arr + __restrict everywhere for 4x compiler software pipelining
 *   - Zero-extract vcmp masks & vector stores in LIVE Stage 1
 *   - Fused row-major O(1) V-blur & branchless 3-segment O(1) H-blur in STILL Stage 2
 *   - Hardware NikonDMA 1D/2D Ping-Pong overlap under -DXM6_USE_NIKON_DMA
 *   - Safe FW_EXT_WORKBUF offset (+0x40 -> 0x41930040) preserving _ZL17m_XmDmaWriteQueue
 */
#include "ricoh_hdf_xm6_v2.h"
#include "xm6_hdf_simd.h"
#include "zf_grain_xm6_kernels.h"
#include <string.h>

#if defined(XM6_SIM_CYCLE_COUNTER)
extern "C" uint64_t xm6_read_cycles(void);
#else
static inline uint64_t xm6_read_cycles(void)
{
    return 0ULL;
}
#endif

/* ============================================================================
 * Optional Z8 ELF0 Hardware NikonDMA 1D/2D Ping-Pong Bindings (Phase 1 Verified)
 * ============================================================================ */

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
typedef struct {
    uint32_t w[8]; /* 32 bytes; MUST be zero-initialized before CreateDescriptor1D/2D! */
} NikonDmaDesc;

extern "C" {
void _ZN8NikonDMA18CreateDescriptor1DEPNS_10DescriptorEjjNS_12TRANSFER_DIRENS_13TRANSFER_MODEE(
    NikonDmaDesc *desc, uint32_t channel, uint32_t length, uint32_t dir, uint32_t mode);
void _ZN8NikonDMA18CreateDescriptor2DEPNS_10DescriptorEjjjjjNS_12TRANSFER_DIRENS_13TRANSFER_MODEE(
    NikonDmaDesc *desc, uint32_t channel, uint32_t width_bytes, uint32_t height,
    uint32_t src_stride, uint32_t dst_stride, uint32_t dir, uint32_t mode);
void _ZN8NikonDMA21DispatchRequestNoSyncEPvPKvPKNS_10DescriptorE(
    void *dst, const void *src, const NikonDmaDesc *desc);
uint32_t _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
    void *dst, const void *src, const NikonDmaDesc *desc);
void _ZN8NikonDMA11WaitRequestEjj(uint32_t channel, uint32_t sync_token);
}

#define NIKON_DMA_CH_READ   0U /* EXT->INT, sync @ IDM 0x0003b800 */
#define NIKON_DMA_CH_WRITE  1U /* INT->EXT, sync @ DRAM 0x41930000 */
#define NIKON_DMA_DIR_E2I   0U
#define NIKON_DMA_DIR_I2E   1U
#define NIKON_DMA_MODE_RAW  0U
#define NIKON_DMA_MODE_10B  4U /* EXPEED 7 hardware 10-bit 3-in-4 unpack/pack */

static XM6_MINSIZE void nikon_dma_prep_1d_mode(NikonDmaDesc *desc, uint32_t ch,
                                               uint32_t length, uint32_t dir, uint32_t mode)
{
    memset(desc, 0, sizeof(*desc));
    _ZN8NikonDMA18CreateDescriptor1DEPNS_10DescriptorEjjNS_12TRANSFER_DIRENS_13TRANSFER_MODEE(
        desc, ch, length, dir, mode);
}

static inline void nikon_dma_prep_1d(NikonDmaDesc *desc, uint32_t ch, uint32_t bytes, uint32_t dir)
{
    nikon_dma_prep_1d_mode(desc, ch, bytes, dir, NIKON_DMA_MODE_RAW);
}

static inline void nikon_dma_desc_r_nosync(void *idm_dst, uint64_t ext_src_addr, const NikonDmaDesc *desc)
{
    _ZN8NikonDMA21DispatchRequestNoSyncEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, desc);
}

static inline uint32_t nikon_dma_desc_r_async(void *idm_dst, uint64_t ext_src_addr, const NikonDmaDesc *desc)
{
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, desc);
}

static inline uint32_t nikon_dma_desc_w_async(uint64_t ext_dst_addr, const void *idm_src, const NikonDmaDesc *desc)
{
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        (void *)(uintptr_t)(uint32_t)ext_dst_addr, idm_src, desc);
}

static XM6_MINSIZE void nikon_dma_prep_2d(NikonDmaDesc *desc, uint32_t ch,
                                          uint32_t width_bytes, uint32_t height,
                                          uint32_t src_stride, uint32_t dst_stride, uint32_t dir)
{
    memset(desc, 0, sizeof(*desc));
    _ZN8NikonDMA18CreateDescriptor2DEPNS_10DescriptorEjjjjjNS_12TRANSFER_DIRENS_13TRANSFER_MODEE(
        desc, ch, width_bytes, height, src_stride, dst_stride, dir, NIKON_DMA_MODE_RAW);
}

static XM6_MINSIZE void nikon_dma_1d_r_nosync(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    if (!bytes) return;
    NikonDmaDesc desc;
    nikon_dma_prep_1d(&desc, NIKON_DMA_CH_READ, bytes, NIKON_DMA_DIR_E2I);
    _ZN8NikonDMA21DispatchRequestNoSyncEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, &desc);
}

static XM6_MINSIZE uint32_t nikon_dma_1d_r_async(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    if (!bytes) return 0U;
    NikonDmaDesc desc;
    nikon_dma_prep_1d(&desc, NIKON_DMA_CH_READ, bytes, NIKON_DMA_DIR_E2I);
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, &desc);
}

static XM6_MINSIZE uint32_t nikon_dma_1d_w_async(uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    if (!bytes) return 0U;
    NikonDmaDesc desc;
    nikon_dma_prep_1d(&desc, NIKON_DMA_CH_WRITE, bytes, NIKON_DMA_DIR_I2E);
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        (void *)(uintptr_t)(uint32_t)ext_dst_addr, idm_src, &desc);
}

static XM6_MINSIZE void nikon_dma_2d_r_nosync(void *idm_dst, uint32_t idm_stride,
                                              uint64_t ext_src_addr, uint32_t ext_stride,
                                              uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return;
    NikonDmaDesc desc;
    if (height_rows == 1U) {
        nikon_dma_prep_1d(&desc, NIKON_DMA_CH_READ, width_bytes, NIKON_DMA_DIR_E2I);
    } else {
        nikon_dma_prep_2d(&desc, NIKON_DMA_CH_READ, width_bytes, height_rows,
                          ext_stride, idm_stride, NIKON_DMA_DIR_E2I);
    }
    _ZN8NikonDMA21DispatchRequestNoSyncEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, &desc);
}

static XM6_MINSIZE uint32_t nikon_dma_2d_r_async(void *idm_dst, uint32_t idm_stride,
                                                 uint64_t ext_src_addr, uint32_t ext_stride,
                                                 uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return 0U;
    NikonDmaDesc desc;
    if (height_rows == 1U) {
        nikon_dma_prep_1d(&desc, NIKON_DMA_CH_READ, width_bytes, NIKON_DMA_DIR_E2I);
    } else {
        nikon_dma_prep_2d(&desc, NIKON_DMA_CH_READ, width_bytes, height_rows,
                          ext_stride, idm_stride, NIKON_DMA_DIR_E2I);
    }
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, &desc);
}

static XM6_MINSIZE void nikon_dma_2d_w_nosync(uint64_t ext_dst_addr, uint32_t ext_stride,
                                              const void *idm_src, uint32_t idm_stride,
                                              uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return;
    NikonDmaDesc desc;
    if (height_rows == 1U) {
        nikon_dma_prep_1d(&desc, NIKON_DMA_CH_WRITE, width_bytes, NIKON_DMA_DIR_I2E);
    } else {
        nikon_dma_prep_2d(&desc, NIKON_DMA_CH_WRITE, width_bytes, height_rows,
                          idm_stride, ext_stride, NIKON_DMA_DIR_I2E);
    }
    _ZN8NikonDMA21DispatchRequestNoSyncEPvPKvPKNS_10DescriptorE(
        (void *)(uintptr_t)(uint32_t)ext_dst_addr, idm_src, &desc);
}

static XM6_MINSIZE uint32_t nikon_dma_2d_w_async(uint64_t ext_dst_addr, uint32_t ext_stride,
                                                 const void *idm_src, uint32_t idm_stride,
                                                 uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return 0U;
    NikonDmaDesc desc;
    if (height_rows == 1U) {
        nikon_dma_prep_1d(&desc, NIKON_DMA_CH_WRITE, width_bytes, NIKON_DMA_DIR_I2E);
    } else {
        nikon_dma_prep_2d(&desc, NIKON_DMA_CH_WRITE, width_bytes, height_rows,
                          idm_stride, ext_stride, NIKON_DMA_DIR_I2E);
    }
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        (void *)(uintptr_t)(uint32_t)ext_dst_addr, idm_src, &desc);
}

static XM6_MINSIZE void nikon_dma_wait(uint32_t ch, uint32_t tok)
{
    _ZN8NikonDMA11WaitRequestEjj(ch, tok);
}

static XM6_MINSIZE void nikon_dma_desc_r_sync(void *idm_dst, uint64_t ext_src_addr, const NikonDmaDesc *desc)
{
    uint32_t tok = nikon_dma_desc_r_async(idm_dst, ext_src_addr, desc);
    nikon_dma_wait(NIKON_DMA_CH_READ, tok);
}

static XM6_MINSIZE void nikon_dma_desc_w_sync(uint64_t ext_dst_addr, const void *idm_src, const NikonDmaDesc *desc)
{
    uint32_t tok = nikon_dma_desc_w_async(ext_dst_addr, idm_src, desc);
    nikon_dma_wait(NIKON_DMA_CH_WRITE, tok);
}

static XM6_MINSIZE void nikon_dma_1d_r_sync(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    if (!bytes) return;
    uint32_t tok = nikon_dma_1d_r_async(idm_dst, ext_src_addr, bytes);
    nikon_dma_wait(NIKON_DMA_CH_READ, tok);
}

static XM6_MINSIZE void nikon_dma_1d_w_sync(uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    if (!bytes) return;
    uint32_t tok = nikon_dma_1d_w_async(ext_dst_addr, idm_src, bytes);
    nikon_dma_wait(NIKON_DMA_CH_WRITE, tok);
}

static XM6_MINSIZE void nikon_dma_2d_r_sync(void *idm_dst, uint32_t idm_stride,
                                            uint64_t ext_src_addr, uint32_t ext_stride,
                                            uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return;
    uint32_t tok = nikon_dma_2d_r_async(idm_dst, idm_stride, ext_src_addr, ext_stride, width_bytes, height_rows);
    nikon_dma_wait(NIKON_DMA_CH_READ, tok);
}

static XM6_MINSIZE void nikon_dma_2d_w_sync(uint64_t ext_dst_addr, uint32_t ext_stride,
                                            const void *idm_src, uint32_t idm_stride,
                                            uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return;
    uint32_t tok = nikon_dma_2d_w_async(ext_dst_addr, ext_stride, idm_src, idm_stride, width_bytes, height_rows);
    nikon_dma_wait(NIKON_DMA_CH_WRITE, tok);
}
#endif

/* ============================================================================
 * Shared Optical HDF Constants & Read-Only Tables (.rodata -> IDM 0x0003bc40+)
 * ============================================================================ */

#define HDF_RGB_R_CR         359
#define HDF_RGB_G_CB          88
#define HDF_RGB_G_CR         183
#define HDF_RGB_B_CB         454

#define HDF_CORE_KNEE_Q16    53248U

#define HDF_GRID_MAX_DIM     344U
#define HDF_GRID_MAX_STRIDE  352U
#define HDF_GRID_N0_CAP      68608U
#define HDF_GRID_N1_CAP      19200U
#define HDF_GRID_N2_CAP       6144U
#define HDF_VROW_PAD            40U
#define HDF_VBLUR_RING_SLOTS     8U
#ifndef HDF_STILL_TILE_PX
#define HDF_STILL_TILE_PX     2048U
#endif


#define HDF_LIVE_W           1024U
#define HDF_LIVE_CW           512U
#define HDF_EVF_W            1280U
#define HDF_EVF_CW            640U
#define HDF_EVF_CW_STRIDE     672U
#define HDF_LIVE_GW           256U
#define HDF_LIVE_G0_CAP      (256U * 171U)
#define HDF_LIVE_G1_CAP      (128U *  86U)
#define HDF_LIVE_G2_CAP      ( 64U *  43U)

enum {
    HDF_CHROMA_422_DIRECT = 0U,
    HDF_CHROMA_420_EVEN   = 1U,
    HDF_CHROMA_420_ODD    = 2U
};

typedef struct {
    uint16_t k_q12;
    uint16_t boost_quad_q14;
    uint16_t boost_core_q14;
} HdfPreset;

static const HdfPreset k_hdf_presets[4] = {
    {   0U,     0U,     0U },
    { 328U, 26214U, 19661U },
    { 592U, 32768U, 24576U },
    { 920U, 37683U, 27853U },
};

/* Orthogonal 3-style optical HDF profiles (100% bit-exact match to ARM64 z8_hdf.c).
 * All w1+w2+w3 == 256 (strict 0.00 EV neutrality); Still blur radii <= 6 (HDF_VBLUR_RING_SLOTS == 8). */
typedef struct {
    uint16_t knee_q16;
    uint16_t quad_inv_span;
    uint8_t  neutrality_q8;
    uint8_t  skip_srgb_thr;
    uint8_t  still_r2_num;
    uint8_t  still_r3_num;
    uint8_t  live_r2a;
    uint8_t  live_r2b;
    uint8_t  live_r3a;
    uint8_t  live_r3b;
    uint8_t  w[3][3]; /* indexed by level - 1 (0=Weak, 1=Med, 2=Strong) */
} HdfStylePreset;

static const HdfStylePreset k_hdf_style_presets[Z8_XM6_HDF_STYLE_COUNT] = {
    /* 0: Standard (100% bit-exact identical to V71.5..r26 baseline) */
    {
        22528U, 1490U, 96U, 158U,
        3U, 5U,
        3U, 4U, 5U, 5U,
        { { 140U, 84U, 32U }, { 124U, 92U, 40U }, { 108U, 98U, 50U } }
    },
    /* 1: Black Mist (clean deep shadows, vivid neon color retention, tight crisp halos) */
    {
        36864U, 2235U, 40U, 158U,
        2U, 3U,
        2U, 2U, 3U, 3U,
        { { 184U, 62U, 10U }, { 172U, 72U, 12U }, { 158U, 82U, 16U } }
    },
    /* 2: White Mist (dreamy backlit veil, milky neutral glow, soft wide lift) */
    {
        14336U, 1252U, 160U, 127U,
        4U, 6U,
        4U, 5U, 6U, 6U,
        { { 92U, 100U, 64U }, { 76U, 104U, 76U }, { 60U, 106U, 90U } }
    }
};

static XM6_NOINLINE uint32_t xm6_udiv32(uint32_t n, uint32_t d);

static inline uint32_t hdf_calc_quad_inv_span(uint32_t knee_q16)
{
    if (knee_q16 == 22528U) return 1490U;
    uint32_t span = (knee_q16 < 65535U) ? (65535U - knee_q16) : 1024U;
    if (span < 1024U) span = 1024U;
    uint32_t inv = xm6_udiv32(64080430U + (span >> 1), span);
    return (inv > 65535U) ? 65535U : inv;
}

static inline short hdf_live_q15_from_q8(uint32_t q8)
{
    return (q8 >= 256U) ? (short)32767 : (short)(q8 << 7);
}

static const uint16_t k_srgb_to_lin_u16[256] XM6_ALIGN32 = {
        0U,    20U,    40U,    60U,    80U,    99U,   119U,   139U,
      159U,   179U,   199U,   219U,   241U,   264U,   288U,   313U,
      340U,   367U,   396U,   427U,   458U,   491U,   526U,   562U,
      599U,   637U,   677U,   718U,   761U,   805U,   851U,   898U,
      947U,   997U,  1048U,  1101U,  1156U,  1212U,  1270U,  1330U,
     1391U,  1453U,  1517U,  1583U,  1651U,  1720U,  1790U,  1863U,
     1937U,  2013U,  2090U,  2170U,  2250U,  2333U,  2418U,  2504U,
     2592U,  2681U,  2773U,  2866U,  2961U,  3058U,  3157U,  3258U,
     3360U,  3464U,  3570U,  3678U,  3788U,  3900U,  4014U,  4129U,
     4247U,  4366U,  4488U,  4611U,  4736U,  4864U,  4993U,  5124U,
     5257U,  5392U,  5530U,  5669U,  5810U,  5953U,  6099U,  6246U,
     6395U,  6547U,  6700U,  6856U,  7014U,  7174U,  7335U,  7500U,
     7666U,  7834U,  8004U,  8177U,  8352U,  8528U,  8708U,  8889U,
     9072U,  9258U,  9445U,  9635U,  9828U, 10022U, 10219U, 10417U,
    10619U, 10822U, 11028U, 11235U, 11446U, 11658U, 11873U, 12090U,
    12309U, 12530U, 12754U, 12980U, 13209U, 13440U, 13673U, 13909U,
    14146U, 14387U, 14629U, 14874U, 15122U, 15371U, 15623U, 15878U,
    16135U, 16394U, 16656U, 16920U, 17187U, 17456U, 17727U, 18001U,
    18277U, 18556U, 18837U, 19121U, 19407U, 19696U, 19987U, 20281U,
    20577U, 20876U, 21177U, 21481U, 21787U, 22096U, 22407U, 22721U,
    23038U, 23357U, 23678U, 24002U, 24329U, 24658U, 24990U, 25325U,
    25662U, 26001U, 26344U, 26688U, 27036U, 27386U, 27739U, 28094U,
    28452U, 28813U, 29176U, 29542U, 29911U, 30282U, 30656U, 31033U,
    31412U, 31794U, 32179U, 32567U, 32957U, 33350U, 33745U, 34143U,
    34544U, 34948U, 35355U, 35764U, 36176U, 36591U, 37008U, 37429U,
    37852U, 38278U, 38706U, 39138U, 39572U, 40009U, 40449U, 40891U,
    41337U, 41785U, 42236U, 42690U, 43147U, 43606U, 44069U, 44534U,
    45002U, 45473U, 45947U, 46423U, 46903U, 47385U, 47871U, 48359U,
    48850U, 49344U, 49841U, 50341U, 50844U, 51349U, 51858U, 52369U,
    52884U, 53401U, 53921U, 54445U, 54971U, 55500U, 56032U, 56567U,
    57105U, 57646U, 58190U, 58737U, 59287U, 59840U, 60396U, 60955U,
    61517U, 62082U, 62650U, 63221U, 63795U, 64372U, 64952U, 65535U,
};

/* ============================================================================
 * Explicit 1D & 2D DMA Wrapper (Zero Global State, Profile Instrumented)
 * ============================================================================ */

#if !defined(__cevaxm6__)
static inline void xm6_vpu_memcpy(void *dst, const void *src, uint32_t bytes)
{
    memcpy(dst, src, bytes);
}
#endif

typedef struct {
    const Z8Xm6DmaOps *ops;
    Z8Xm6HdfProfile   *prof;
} HdfDmaCtx;

static XM6_MINSIZE void hdf_dma_1d_r(const HdfDmaCtx *d, void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    if (!bytes) return;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    (void)d;
    nikon_dma_1d_r_sync(idm_dst, ext_src_addr, bytes);
#else
    if (d->ops && d->ops->dma_1d_ext_to_idm) {
        d->ops->dma_1d_ext_to_idm(d->ops->ctx, idm_dst, ext_src_addr, bytes);
    } else {
#if defined(__cevaxm6__)
        xm6_vpu_memcpy(idm_dst, (const void *)(uintptr_t)ext_src_addr, bytes);
#else
        memcpy(idm_dst, (const void *)(uintptr_t)ext_src_addr, bytes);
#endif
    }
    if (d->prof) {
        d->prof->dma_ext_to_idm_bytes += bytes;
        d->prof->dma_ext_to_idm_calls += 1U;
    }
#endif
}

static XM6_MINSIZE void hdf_dma_1d_w(const HdfDmaCtx *d, uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    if (!bytes) return;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    (void)d;
    nikon_dma_1d_w_sync(ext_dst_addr, idm_src, bytes);
#else
    if (d->ops && d->ops->dma_1d_idm_to_ext) {
        d->ops->dma_1d_idm_to_ext(d->ops->ctx, ext_dst_addr, idm_src, bytes);
    } else {
#if defined(__cevaxm6__)
        xm6_vpu_memcpy((void *)(uintptr_t)ext_dst_addr, idm_src, bytes);
#else
        memcpy((void *)(uintptr_t)ext_dst_addr, idm_src, bytes);
#endif
    }
    if (d->prof) {
        d->prof->dma_idm_to_ext_bytes += bytes;
        d->prof->dma_idm_to_ext_calls += 1U;
    }
#endif
}

#if !(defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA))
static XM6_MINSIZE void hdf_dma_1d_u10(const HdfDmaCtx *d, uint16_t *idm_u16,
                                       uint64_t ext_addr, uint32_t n_samples, uint32_t is_write)
{
    if (!n_samples) return;
    uint32_t groups = xm6_udiv32(n_samples + 2U, 3U);
    uint32_t n3 = groups * 3U;
    uint32_t packed_bytes = groups * 4U;
    uint8_t tmp[11024U];
    if (is_write) {
        zf_xm6_pack_10bit_3in4_sw(tmp, idm_u16, n3, Z8_HIF_3IN4_PACK_ORDER);
        hdf_dma_1d_w(d, ext_addr, tmp, packed_bytes);
    } else {
        hdf_dma_1d_r(d, tmp, ext_addr, packed_bytes);
        zf_xm6_unpack_10bit_3in4_sw(idm_u16, tmp, n3, Z8_HIF_3IN4_PACK_ORDER);
    }
}

static inline void hdf_dma_1d_r_u10(const HdfDmaCtx *d, uint16_t *idm_u16,
                                    uint64_t ext_src_addr, uint32_t n_samples)
{
    hdf_dma_1d_u10(d, idm_u16, ext_src_addr, n_samples, 0U);
}

static inline void hdf_dma_1d_w_u10(const HdfDmaCtx *d, uint64_t ext_dst_addr,
                                    const uint16_t *idm_u16, uint32_t n_samples)
{
    hdf_dma_1d_u10(d, (uint16_t *)idm_u16, ext_dst_addr, n_samples, 1U);
}
#endif

static XM6_MINSIZE void hdf_dma_2d_r(const HdfDmaCtx *d,
                                     void *idm_dst, uint32_t idm_stride,
                                     uint64_t ext_src_addr, uint32_t ext_stride,
                                     uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    (void)d;
    nikon_dma_2d_r_sync(idm_dst, idm_stride, ext_src_addr, ext_stride, width_bytes, height_rows);
#else
    if (d->ops && d->ops->dma_2d_ext_to_idm) {
        d->ops->dma_2d_ext_to_idm(d->ops->ctx, idm_dst, idm_stride,
                                  ext_src_addr, ext_stride, width_bytes, height_rows);
        if (d->prof) {
            d->prof->dma_ext_to_idm_bytes += (uint64_t)width_bytes * height_rows;
            d->prof->dma_ext_to_idm_calls += 1U;
        }
        return;
    }
    uint8_t *dst_p = (uint8_t *)idm_dst;
    XM6_NO_VEC_UNROLL
    for (uint32_t r = 0U; r < height_rows; ++r) {
        hdf_dma_1d_r(d, dst_p + (size_t)r * idm_stride,
                     ext_src_addr + (uint64_t)r * ext_stride, width_bytes);
    }
#endif
}

static XM6_MINSIZE void hdf_dma_2d_w(const HdfDmaCtx *d,
                                     uint64_t ext_dst_addr, uint32_t ext_stride,
                                     const void *idm_src, uint32_t idm_stride,
                                     uint32_t width_bytes, uint32_t height_rows)
{
    if (!width_bytes || !height_rows) return;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    (void)d;
    nikon_dma_2d_w_sync(ext_dst_addr, ext_stride, idm_src, idm_stride, width_bytes, height_rows);
#else
    if (d->ops && d->ops->dma_2d_idm_to_ext) {
        d->ops->dma_2d_idm_to_ext(d->ops->ctx, ext_dst_addr, ext_stride,
                                  idm_src, idm_stride, width_bytes, height_rows);
        if (d->prof) {
            d->prof->dma_idm_to_ext_bytes += (uint64_t)width_bytes * height_rows;
            d->prof->dma_idm_to_ext_calls += 1U;
        }
        return;
    }
    const uint8_t *src_p = (const uint8_t *)idm_src;
    XM6_NO_VEC_UNROLL
    for (uint32_t r = 0U; r < height_rows; ++r) {
        hdf_dma_1d_w(d, ext_dst_addr + (uint64_t)r * ext_stride,
                     src_p + (size_t)r * idm_stride, width_bytes);
    }
#endif
}

/* ============================================================================
 * Fast Scalar Tail Helpers (Zero 64-bit Division!)
 * ============================================================================ */

/* Single -O3 inline-divstep 32-bit unsigned division leaf (ZERO __udiv* libgcc UND from minsize funcs!) */
static XM6_NOINLINE uint32_t xm6_udiv32(uint32_t n, uint32_t d)
{
    return n / d;
}

/* Exact 32-bit (uint32_t)((1ULL << 32) / d) + 1U for d >= 1 (ZERO __udivdi3!) */
static inline uint32_t xm6_rcp_u32_plus1(uint32_t d)
{
    return xm6_udiv32(0U - d, d) + 2U;
}

static inline int32_t ashr_s32(int32_t x, uint32_t sh)
{
    if (x >= 0) return (int32_t)((uint32_t)x >> sh);
    return (int32_t)(~((~(uint32_t)x) >> sh));
}

static inline uint8_t clamp_u8(int32_t v)
{
    if (v < 0) return 0U;
    if (v > 255) return 255U;
    return (uint8_t)v;
}

static inline uint16_t clamp_u10(int32_t v)
{
    if (v < 0) return 0U;
    if (v > 1023) return 1023U;
    return (uint16_t)v;
}

static inline int16_t sqrdmulh_s16_fast(int16_t a, int16_t b)
{
    if (a == -32768 && b == -32768) return 32767;
    int32_t p = (int32_t)a * (int32_t)b + 16384;
    return (int16_t)ashr_s32(p, 15U);
}

static inline int16_t srshr1_s16_fast(int16_t a)
{
    return (int16_t)ashr_s32((int32_t)a + 1, 1U);
}

static inline int16_t srshr2_s16_fast(int16_t a)
{
    return (int16_t)ashr_s32((int32_t)a + 2, 2U);
}

static inline uint32_t clz16(uint16_t v)
{
    if (v == 0U) return 16U;
    uint32_t n = 0U;
    if ((v & 0xFF00U) == 0U) { n += 8U; v = (uint16_t)(v << 8); }
    if ((v & 0xF000U) == 0U) { n += 4U; v = (uint16_t)(v << 4); }
    if ((v & 0xC000U) == 0U) { n += 2U; v = (uint16_t)(v << 2); }
    if ((v & 0x8000U) == 0U) { n += 1U; }
    return n;
}

static inline uint32_t ctz32_portable(uint32_t v)
{
    uint32_t n = 0U;
    if ((v & 0x0000FFFFU) == 0U) { n += 16U; v >>= 16; }
    if ((v & 0x000000FFU) == 0U) { n +=  8U; v >>=  8; }
    if ((v & 0x0000000FU) == 0U) { n +=  4U; v >>=  4; }
    if ((v & 0x00000003U) == 0U) { n +=  2U; v >>=  2; }
    if ((v & 0x00000001U) == 0U) { n +=  1U; }
    return n;
}

static inline uint16_t knot16_eval_fast(uint8_t x, const uint16_t base[16], const uint8_t slp[16])
{
    uint32_t hi  = (uint32_t)x >> 4;
    uint32_t lo2 = ((uint32_t)x & 15U) << 1;
    return (uint16_t)((uint32_t)base[hi] + (uint32_t)slp[hi] * lo2);
}

static inline uint8_t clz_umull64_lin15_to_srgb_scalar(uint16_t o)
{
    uint32_t lz  = clz16(o);
    uint16_t n   = (uint16_t)((uint32_t)o << lz);
    uint8_t n_hi = (uint8_t)(n >> 8);
    uint8_t m_idx = (uint8_t)(((uint8_t)(n_hi + n_hi)) >> 2);
    uint8_t bv   = (lz < 16U) ? k_xm6_cp.clz_base[lz]  : 0U;
    uint8_t sv   = (lz < 16U) ? k_xm6_cp.clz_scale[lz] : 0U;
    uint8_t dv   = k_xm6_cp.clz_dm[m_idx];
    uint32_t d8  = ((uint32_t)sv * (uint32_t)dv + 128U) >> 8;
    uint32_t out = (uint32_t)bv + d8;
    return (uint8_t)((out > 255U) ? 255U : out);
}

static inline uint8_t hdf_comp_px_q15_scalar(uint8_t vx, uint16_t sk, uint32_t lvl_idx)
{
    uint16_t t1  = knot16_eval_fast(vx, k_xm6_cp.invk_base[lvl_idx], k_xm6_cp.invk_slp[lvl_idx]);
    uint16_t u15 = (uint16_t)(t1 + sk);
    uint16_t o15 = u15;
    if (u15 > 25600U) {
        uint16_t l15 = knot16_eval_fast(vx, k_xm6_cp.lin_base, k_xm6_cp.lin_slp);
        uint32_t pa  = 25600U;
        uint32_t uk2 = (u15 < 35840U) ? u15 : 35840U;
        uint32_t pb  = (uk2 - 25600U) >> 1;
        uint32_t utop = (u15 < 52224U) ? u15 : 52224U;
        uint32_t pc  = (utop > 35840U) ? ((utop - 35840U) >> 3) : 0U;
        uint16_t p15 = (uint16_t)(pa + pb + pc);
        o15 = (u15 > l15) ? ((l15 > p15) ? l15 : p15) : u15;
        if (o15 > 32767U) o15 = 32767U;
    }
    return clz_umull64_lin15_to_srgb_scalar(o15);
}

/* ============================================================================
 * Shared 3-Micro-Pass Zero-Branch Stage 3 Composite Kernel (VLIW Software-Pipelined!)
 *
 * Pass 1: u_buf[i] = knot16_invk(src[i]) + sk[i], tracks tile_umax (4 const regs -> 4x pipelined!)
 * Pass 1b (COLD, only if tile_umax > 25600): branchless vectorized shoulder on u_buf[]
 * Pass 2: dst[i] = CLZ(u_buf[i]) (5 const regs -> 4x pipelined, ZERO stalls!)
 *
 * NOTE: sk_p and u_buf MAY alias (in-place overwrite of tile_s[ch]), while src_p MUST NOT
 *       alias u_buf. dst_p MAY alias src_p (Pass 2 only runs after Pass 1b finishes reading src_p!).
 * ============================================================================ */

static XM6_NOINLINE void xm6_comp_planar_u15(const uint8_t *src_p,
                                             const uint16_t * XM6_RESTRICT sk_p,
                                             uint16_t * XM6_RESTRICT u_buf,
                                             uint8_t *dst_p,
                                             uint32_t tn, uint32_t lvl_idx)
{
#if defined(__cevaxm6__)
    uint32_t n32 = tn & ~31U;
    if (n32 > 0U) {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        /* Micro-Pass 1: knot16_invk(src) + sk -> u_buf (flat single SWP loop, 0.18 c/px/ch!) */
        ushort16 tile_umax = (ushort16)0U;
        {
            const uint8_t * XM6_RESTRICT sp = src_p;
            const ushort16 invk_base = *(const ushort16 *)cp->invk_base[lvl_idx];
            const uchar32  invk_slp  = *(const uchar32  *)cp->invk_slp[lvl_idx];
            const uchar32  rot16     = *(const uchar32  *)cp->rot16;
            for (uint32_t i = 0U; i < n32; i += 32U) {
                uchar32  vx  = *(const uchar32  *)(sp    + i);
                ushort16 sk0 = *(const ushort16 *)(sk_p  + i);
                ushort16 sk1 = *(const ushort16 *)(sk_p  + i + 16U);
                ushort32 t1  = xm6_knot16_32px_fast(vx, invk_base, invk_slp, rot16);
                ushort16 u0  = t1.lo + sk0;
                ushort16 u1  = t1.hi + sk1;
                tile_umax = vmax(tile_umax, vmax(u0, u1));
                *(ushort16 *)(u_buf + i)       = u0;
                *(ushort16 *)(u_buf + i + 16U) = u1;
            }
        }
        /* Micro-Pass 1b (COLD): tile-level pure SWP branchless shoulder fixup */
        if (__builtin_expect(vcmp(gt, tile_umax, (unsigned short)25600U) != 0U, 0)) {
            if (__builtin_expect(n32 <= 512U, 1)) {
                xm6_shoulder_pass_tile(src_p, u_buf, n32);
            } else {
                xm6_shoulder_dispatch_long(src_p, u_buf, n32);
            }
        }
        /* Micro-Pass 2: True 128-px single-block CLZ (ZERO mid-loop branch, 3-VPU saturated!) */
        {
            uint8_t * XM6_RESTRICT dp = dst_p;
            const uchar32 clz_base  = *(const uchar32 *)cp->clz_base;
            const uchar32 clz_scale = *(const uchar32 *)cp->clz_scale;
            const uchar32 clz_dm_lo = *(const uchar32 *)(cp->clz_dm);
            const uchar32 clz_dm_hi = *(const uchar32 *)(cp->clz_dm + 32);
            uint32_t i = 0U;
            _Pragma("clang loop unroll(disable)")
            for (; i + 128U <= n32; i += 128U) {
                xm6_clz_lin15_to_srgb_128px(u_buf + i, dp + i, clz_base, clz_scale, clz_dm_lo, clz_dm_hi);
            }
            XM6_NO_VEC_UNROLL
            for (; i < n32; i += 32U) {
                *(uchar32 *)(dp + i) = xm6_clz_lin15_to_srgb_32px(
                    *(const ushort16 *)(u_buf + i), *(const ushort16 *)(u_buf + i + 16U),
                    clz_base, clz_scale, clz_dm_lo, clz_dm_hi);
            }
        }
    }
#else
    (void)u_buf;
    uint32_t n32 = 0U;
#endif
    XM6_NO_VEC_UNROLL
    for (uint32_t i = n32; i < tn; ++i) {
        dst_p[i] = hdf_comp_px_q15_scalar(src_p[i], sk_p[i], lvl_idx);
    }
}

/* ============================================================================
 * Engine A: LIVE_256_YC (1024x{680,682} NV12) — 256-bit XM6 VPU Vectorized
 * ============================================================================ */

typedef struct {
    uint16_t grid_r[HDF_LIVE_G0_CAP];
    uint16_t grid_g[HDF_LIVE_G0_CAP];
    uint16_t grid_b[HDF_LIVE_G0_CAP];
    uint16_t grid_y[HDF_LIVE_G0_CAP];
    uint8_t  r256[HDF_LIVE_G0_CAP];
    uint8_t  g256[HDF_LIVE_G0_CAP];
    uint8_t  b256[HDF_LIVE_G0_CAP];
    uint32_t c_edge_mask[172];
    uint32_t y_edge_mask[172];
} Xm6LiveV2ExtWs;

/* 64 KiB Multi-Bank Tiled IDM Layout (CEVA-XM6 4x64 KiB blocks -> ZERO LS0||LS1 bank conflicts + 16x fewer DMA calls!) */
#define HDF_LIVE_TILE_ROWS 16U
#define HDF_LIVE_GY_BATCH  32U

/* 0 B .rodata EVF permute tables (512 B total, initialized once in IDM per frame) */
typedef struct {
    uint8_t r52_a[32]      XM6_ALIGN32;
    uint8_t r52_b[32]      XM6_ALIGN32;
    uint8_t r52_c[32]      XM6_ALIGN32;
    uint8_t q4_0[32]       XM6_ALIGN32;
    uint8_t q4_1[32]       XM6_ALIGN32;
    uint8_t q4_2[32]       XM6_ALIGN32;
    uint8_t q4_3[32]       XM6_ALIGN32;
    uint8_t exp20_lo[32]   XM6_ALIGN32;
    uint8_t exp20_tail[32] XM6_ALIGN32;
    uint8_t hl_m0[32]      XM6_ALIGN32;
    uint8_t hl_m1[32]      XM6_ALIGN32;
    uint8_t hl_m2[32]      XM6_ALIGN32;
    uint8_t hl_f0[32]      XM6_ALIGN32;
    uint8_t hl_f1[32]      XM6_ALIGN32;
    uint8_t hl_f2[32]      XM6_ALIGN32;
    uint8_t rot8[32]       XM6_ALIGN32;
} EvfPermTbls;

typedef union {
    struct {
        /* Bank 0 (0x00000..0x0FFFF): y_rows + boost (8.1 KiB) */
        union {
            struct {
                uint8_t  y_rows[2][4][HDF_LIVE_W]                     XM6_ALIGN32;
                int16_t  boost_u16[64]                                XM6_ALIGN32;
            };
            uint8_t _b0_span[65536U];
        };
        /* Bank 1 (0x10000..0x1FFFF): c_rows (4 KiB) */
        union {
            struct {
                uint8_t  c_rows[2][2][HDF_LIVE_W]                     XM6_ALIGN32;
            };
            uint8_t _b1_span[65536U];
        };
        /* Bank 2 (0x20000..0x2FFFF): 16-row tiled outputs (36 KiB, 3-way separated from y & c reads!) */
        uint8_t  r256_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]           XM6_ALIGN32;
        uint8_t  g256_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]           XM6_ALIGN32;
        uint8_t  b256_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]           XM6_ALIGN32;
        uint16_t gr_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]             XM6_ALIGN32;
        uint16_t gg_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]             XM6_ALIGN32;
        uint16_t gb_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]             XM6_ALIGN32;
    } s1;
    struct {
        /* Bank 0..1 (0x00000..0x1FFFF): grid_ch (kept resident for grid_b -> grid_y!) + box_tmp */
        union {
            struct {
                uint16_t grid_ch[HDF_LIVE_G0_CAP] XM6_ALIGN32;
                uint16_t box_tmp[HDF_LIVE_G1_CAP] XM6_ALIGN32;
            };
            uint8_t _b01_span[131072U];
        };
        /* Bank 2 (0x20000..0x2FFFF): union of pyramid work (28.6 KiB) & 32-row gy batch (48 KiB) */
        union {
            struct {
                uint16_t lvl1[HDF_LIVE_G1_CAP]    XM6_ALIGN32;
                uint16_t lvl2[HDF_LIVE_G2_CAP]    XM6_ALIGN32;
                int16_t  htmp[288]                XM6_ALIGN32;
                int16_t  vrow1[160]               XM6_ALIGN32;
                int16_t  vrow2[96]                XM6_ALIGN32;
            };
            struct {
                uint16_t r_blk[HDF_LIVE_GY_BATCH * HDF_LIVE_GW] XM6_ALIGN32;
                uint16_t g_blk[HDF_LIVE_GY_BATCH * HDF_LIVE_GW] XM6_ALIGN32;
                uint16_t y_blk[HDF_LIVE_GY_BATCH * HDF_LIVE_GW] XM6_ALIGN32;
            } gy;
        };
    } s2;
    struct {
        /* Bank 0 (0x00000..0x0FFFF): y_rows, gy_tile[18], r/g/b_in_tile[16], ex_rgb_in, ex_cb_u (~34.8 KiB) */
        union {
            struct {
                uint8_t  y_rows[2][4][HDF_LIVE_W]                     XM6_ALIGN32;
                uint16_t gy_tile[HDF_LIVE_TILE_ROWS + 2U][HDF_LIVE_GW] XM6_ALIGN32;
                uint8_t  r_in_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]   XM6_ALIGN32;
                uint8_t  g_in_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]   XM6_ALIGN32;
                uint8_t  b_in_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]   XM6_ALIGN32;
                uint8_t  ex_rgb_in[3][HDF_LIVE_W]                     XM6_ALIGN32;
                int16_t  ex_cb_u[HDF_LIVE_W]                          XM6_ALIGN32;
            };
            uint8_t _b0_span[65536U];
        };
        /* Bank 1 (0x10000..0x1FFFF): c_rows, gr/gg/gb_tile[16], vrow_y_1024, r/g/b_out, ex_rgb_out, ex_s, ex_cr_u, exact_uv (~44.8 KiB) */
        union {
            struct {
                uint8_t  c_rows[2][2][HDF_LIVE_W]                     XM6_ALIGN32;
                uint16_t gr_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]     XM6_ALIGN32;
                uint16_t gg_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]     XM6_ALIGN32;
                uint16_t gb_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]     XM6_ALIGN32;
                uint16_t vrow_y_1024[HDF_LIVE_W]                      XM6_ALIGN32;
                uint8_t  r_out[HDF_LIVE_GW]                           XM6_ALIGN32;
                uint8_t  g_out[HDF_LIVE_GW]                           XM6_ALIGN32;
                uint8_t  b_out[HDF_LIVE_GW]                           XM6_ALIGN32;
                uint8_t  ex_rgb_out[3][HDF_LIVE_W]                    XM6_ALIGN32;
                uint16_t ex_s[3][HDF_LIVE_W]                          XM6_ALIGN32;
                int16_t  ex_cr_u[HDF_LIVE_W]                          XM6_ALIGN32;
                uint8_t  exact_uv[2048]                               XM6_ALIGN32;
            };
            uint8_t _b1_span[65536U];
        };
        /* Bank 2 (0x20000..0x2FFFF): u_tmp, vrow_y_256, fallback gy_r0/r1, fused gtile & pre_grain_y (3-way bank-separated!) */
        uint16_t u_tmp[HDF_LIVE_W]                                    XM6_ALIGN32;
        uint16_t vrow_y_256[HDF_LIVE_GW + 16U]                        XM6_ALIGN32;
        uint16_t gy_r0_fb[HDF_LIVE_GW]                                XM6_ALIGN32;
        uint16_t gy_r1_fb[HDF_LIVE_GW]                                XM6_ALIGN32;
        int8_t   gtile_rows[2][4][Z8_XM6_HDF_GTILE_W]                 XM6_ALIGN32;
        uint8_t  pre_grain_y[2][4][HDF_LIVE_W]                        XM6_ALIGN32;
    } s3;
    struct {
        /* Bank 0 (0x00000..0x0FFFF): y_rows[2][6][1280], evf_y640, boost, perm, slow_tmp (~18.3 KiB) */
        union {
            struct {
                uint8_t     y_rows[2][6][HDF_EVF_W]                   XM6_ALIGN32;
                uint8_t     evf_y640[3][HDF_EVF_CW_STRIDE]            XM6_ALIGN32;
                int16_t     boost_u16[64]                             XM6_ALIGN32;
                EvfPermTbls perm                                      XM6_ALIGN32;
                uint8_t     slow_rgb[3][32]                           XM6_ALIGN32;
                uint16_t    slow_e[3][32]                             XM6_ALIGN32;
            };
            uint8_t _b0_span[65536U];
        };
        /* Bank 1 (0x10000..0x1FFFF): c_rows[2][3][1280], evf_cb640, evf_cr640 (~11.7 KiB) */
        union {
            struct {
                uint8_t  c_rows[2][3][HDF_EVF_W]                      XM6_ALIGN32;
                uint8_t  evf_cb640[3][HDF_EVF_CW_STRIDE]              XM6_ALIGN32;
                uint8_t  evf_cr640[3][HDF_EVF_CW_STRIDE]              XM6_ALIGN32;
            };
            uint8_t _b1_span[65536U];
        };
        /* Bank 2 (0x20000..0x2FFFF): 16-row tiled outputs (36 KiB) */
        uint8_t  r256_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]           XM6_ALIGN32;
        uint8_t  g256_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]           XM6_ALIGN32;
        uint8_t  b256_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]           XM6_ALIGN32;
        uint16_t gr_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]             XM6_ALIGN32;
        uint16_t gg_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]             XM6_ALIGN32;
        uint16_t gb_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]             XM6_ALIGN32;
    } s1_evf;
    struct {
        /* Bank 0 (0x00000..0x0FFFF): y_rows[2][6][1280], gy_tile[18], r/g/b_in_tile[16], ex_rgb_in, ex_cb_u (~41.7 KiB) */
        union {
            struct {
                uint8_t  y_rows[2][6][HDF_EVF_W]                      XM6_ALIGN32;
                uint16_t gy_tile[HDF_LIVE_TILE_ROWS + 2U][HDF_LIVE_GW] XM6_ALIGN32;
                uint8_t  r_in_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]   XM6_ALIGN32;
                uint8_t  g_in_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]   XM6_ALIGN32;
                uint8_t  b_in_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]   XM6_ALIGN32;
                uint8_t  ex_rgb_in[3][960]                            XM6_ALIGN32;
                int16_t  ex_cb_u[960]                                 XM6_ALIGN32;
            };
            uint8_t _b0_span[65536U];
        };
        /* Bank 1 (0x10000..0x1FFFF): c_rows[2][3][1280]+pad, gr/gg/gb_tile[16], vrow_y_1280, r/g/b_out, ex_* (~46.2 KiB) */
        union {
            struct {
                uint8_t  c_rows[2][3][HDF_EVF_W]                      XM6_ALIGN32;
                uint8_t  c_rows_pad[32]                               XM6_ALIGN32;
                uint16_t gr_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]     XM6_ALIGN32;
                uint16_t gg_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]     XM6_ALIGN32;
                uint16_t gb_tile[HDF_LIVE_TILE_ROWS][HDF_LIVE_GW]     XM6_ALIGN32;
                uint16_t vrow_y_1280[HDF_EVF_W]                       XM6_ALIGN32;
                uint8_t  r_out[HDF_LIVE_GW]                           XM6_ALIGN32;
                uint8_t  g_out[HDF_LIVE_GW]                           XM6_ALIGN32;
                uint8_t  b_out[HDF_LIVE_GW]                           XM6_ALIGN32;
                uint8_t  ex_rgb_out[3][960]                           XM6_ALIGN32;
                uint16_t ex_s[3][960]                                 XM6_ALIGN32;
                int16_t  ex_cr_u[960]                                 XM6_ALIGN32;
            };
            uint8_t _b1_span[65536U];
        };
        /* Bank 2 (0x20000..0x2FFFF): u_tmp, vrow_y_256, gy_r0/r1_fb, dcb/dcr, perm, fused gtile & pre_grain_y (~27.2 KiB) */
        uint16_t    u_tmp[HDF_EVF_W]                                  XM6_ALIGN32;
        uint16_t    vrow_y_256[HDF_LIVE_GW + 32U]                     XM6_ALIGN32;
        uint16_t    gy_r0_fb[HDF_LIVE_GW]                             XM6_ALIGN32;
        uint16_t    gy_r1_fb[HDF_LIVE_GW]                             XM6_ALIGN32;
        int16_t     dcb[HDF_LIVE_GW]                                  XM6_ALIGN32;
        int16_t     dcr[HDF_LIVE_GW]                                  XM6_ALIGN32;
        EvfPermTbls perm                                              XM6_ALIGN32;
        int8_t      gtile_rows[2][6][Z8_XM6_HDF_GTILE_W]              XM6_ALIGN32;
        uint8_t     pre_grain_y[2][6][HDF_EVF_W]                      XM6_ALIGN32;
    } s3_evf;
} Xm6LiveV2IdmWs;

typedef char z8_hdf_v2_chk_live_ext[(sizeof(Xm6LiveV2ExtWs) <= (Z8_XM6_HDF_EXT_BYTES - 64U)) ? 1 : -1];
typedef char z8_hdf_v2_chk_live_idm[(sizeof(Xm6LiveV2IdmWs) <= Z8_XM6_HDF_IDM_BYTES) ? 1 : -1];

typedef struct {
    uint32_t dst_h, src_h, den, right_lim, p, g, rem, inv_den;
} LiveVCoordStep;

static XM6_MINSIZE void live_vcoord_init(LiveVCoordStep *st, uint32_t dst_h, uint32_t src_h)
{
    st->dst_h     = dst_h;
    st->src_h     = src_h;
    st->den       = 2U * dst_h;
    st->right_lim = (2U * src_h - 1U) * dst_h;
    st->p         = src_h;
    st->g         = 0U;
    st->rem       = 0U;
    st->inv_den   = xm6_rcp_u32_plus1(st->den);
}

static inline __attribute__((always_inline)) void live_vcoord_next(LiveVCoordStep *st, uint32_t *gy0, uint32_t *gy1, uint32_t *fy_q8)
{
    uint32_t p = st->p;
    st->p = p + 2U * st->src_h;
    if (p <= st->dst_h) {
        *gy0 = 0U; *gy1 = 0U; *fy_q8 = 0U;
        return;
    }
    if (p >= st->right_lim) {
        *gy0 = st->src_h - 1U; *gy1 = st->src_h - 1U; *fy_q8 = 0U;
        return;
    }
    uint32_t num = p - st->dst_h;
    uint32_t g   = st->g;
    uint32_t rem = num - g * st->den;
    if (rem >= st->den) {
        rem -= st->den;
        ++g;
    }
    st->g = g;
    uint32_t fy = (uint32_t)(((uint64_t)(rem * 256U + st->dst_h) * st->inv_den) >> 32);
    if (fy >= 256U) {
        g += 1U;
        fy = 0U;
    }
    if (g >= st->src_h - 1U) {
        *gy0 = st->src_h - 1U; *gy1 = st->src_h - 1U; *fy_q8 = 0U;
    } else {
        *gy0 = g; *gy1 = g + 1U; *fy_q8 = fy;
    }
}

#if defined(__cevaxm6__)

static inline ushort16 xm6_knot16_lin_16px(uchar32 vx, ushort16 lin_base, uchar32 lin_slp)
{
    uchar32 hi  = (uchar32)vshiftr(vx, (unsigned char)4U);
    uchar32 lo2 = (uchar32)vshiftl((uchar32)(vx & (uchar32)15U), (char)1);
    uchar32 slp = (uchar32)vperm(lin_slp, lin_slp, hi);
    ushort16 b  = (ushort16)vperm(lin_base, lin_base, hi);
    return vmac(slp.lo, lo2.lo, b);
}

static inline void xm6_live_s1_energy_16(uchar32 ys_v, uchar32 cb_v, uchar32 cr_v,
                                         const int16_t * XM6_RESTRICT boost_u16,
                                         ushort16 lin_base, uchar32 lin_slp,
                                         short c_neu, short c_src,
                                         ushort16 &er_out, ushort16 &eg_out, ushort16 &eb_out,
                                         uchar32 &r_out, uchar32 &g_out, uchar32 &b_out)
{
    short16 cb  = (short16)vcast(cb_v.lo) - (short16)128;
    short16 crv = (short16)vcast(cr_v.lo) - (short16)128;
    short16 ys  = (short16)vcast(ys_v.lo);

    short16 dr = crv + xm6_sqrdmulh_s(crv, (short)(103 << 7));
    short16 db = cb  + xm6_sqrdmulh_s(cb,  (short)(198 << 7));
    short16 dg = -(xm6_sqrdmulh_s(cb, (short)(88 << 7)) + xm6_sqrdmulh_s(crv, (short)(183 << 7)));

    short16 vr = vclip((short16)(ys + dr), (short)0, (short)255);
    short16 vg = vclip((short16)(ys + dg), (short)0, (short)255);
    short16 vb = vclip((short16)(ys + db), (short)0, (short)255);

    r_out.lo = vcast(satu, vr);
    g_out.lo = vcast(satu, vg);
    b_out.lo = vcast(satu, vb);

    ushort16 lr = xm6_knot16_lin_16px(r_out, lin_base, lin_slp);
    ushort16 lg = xm6_knot16_lin_16px(g_out, lin_base, lin_slp);
    ushort16 lb = xm6_knot16_lin_16px(b_out, lin_base, lin_slp);

    ushort16 lmax = vmax(vmax(lr, lg), lb);
    short16 llum_s = vaddsats16(
        vaddsats16(xm6_sqrdmulh_s((short16)lr, (short)(77 << 7)),
                   xm6_sqrdmulh_s((short16)lg, (short)(150 << 7))),
        xm6_sqrdmulh_s((short16)lb, (short)(29 << 7)));
    ushort16 lpeak7 = (ushort16)(lmax - (ushort16)vshiftr(lmax, (unsigned char)3U));
    ushort16 ldrv   = vmax((ushort16)llum_s, lpeak7);

    ushort16 bidx = (ushort16)vshiftr(ldrv, (unsigned char)9U);
    short16  bh   = xm6_boost64_lookup_16(bidx,
                                          *(const short16 *)(boost_u16 +  0U),
                                          *(const short16 *)(boost_u16 + 16U),
                                          *(const short16 *)(boost_u16 + 32U),
                                          *(const short16 *)(boost_u16 + 48U));
    short16 nt   = xm6_sqrdmulh_s((short16)ldrv, c_neu);

    short16 mr = vaddsats16(xm6_sqrdmulh_s((short16)lr, c_src), nt);
    short16 mg = vaddsats16(xm6_sqrdmulh_s((short16)lg, c_src), nt);
    short16 mb = vaddsats16(xm6_sqrdmulh_s((short16)lb, c_src), nt);

    ushort16 lr4 = (ushort16)vshiftr((ushort16)(lr + (ushort16)2U), (unsigned char)2U);
    ushort16 lg4 = (ushort16)vshiftr((ushort16)(lg + (ushort16)2U), (unsigned char)2U);
    ushort16 lb4 = (ushort16)vshiftr((ushort16)(lb + (ushort16)2U), (unsigned char)2U);

    const ushort16 v32767 = (ushort16)32767U;
    er_out = vmin((ushort16)(lr4 + (ushort16)xm6_sqrdmulh_v(bh, mr)), v32767);
    eg_out = vmin((ushort16)(lg4 + (ushort16)xm6_sqrdmulh_v(bh, mg)), v32767);
    eb_out = vmin((ushort16)(lb4 + (ushort16)xm6_sqrdmulh_v(bh, mb)), v32767);
}

static XM6_MINSIZE void live_s1_rowpair_mono_256(const uint8_t * XM6_RESTRICT y0, const uint8_t * XM6_RESTRICT y1,
                                                  const uint8_t * XM6_RESTRICT y2, const uint8_t * XM6_RESTRICT y3,
                                                  const int16_t * XM6_RESTRICT boost_u16,
                                                  uint16_t * XM6_RESTRICT gr_out)
{
    const Xm6ConstPool *cp  = xm6_cp_ptr();
    const ushort16 lin_base = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp  = *(const uchar32  *)cp->lin_slp;
    const uchar32  even_idx = *(const uchar32  *)cp->even16;
    const uchar32  odd_idx  = *(const uchar32  *)cp->odd16;
    XM6_NO_UNROLL
    for (uint32_t chunk = 0U; chunk < HDF_LIVE_GW / 8U; ++chunk) {
        uint32_t boff = chunk * 32U;
        uchar32 y0_32 = *(const uchar32 *)(y0 + boff);
        uchar32 y1_32 = *(const uchar32 *)(y1 + boff);
        uchar32 ys0   = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y0_32, y0_32, even_idx), (uchar32)vperm(y0_32, y0_32, odd_idx)),
                                     xm6_urhadd_u8((uchar32)vperm(y1_32, y1_32, even_idx), (uchar32)vperm(y1_32, y1_32, odd_idx)));
        ushort16 lr0 = xm6_knot16_lin_16px(ys0, lin_base, lin_slp);
        short16  bh0 = vpld(boost_u16, vshiftr(lr0, (unsigned char)9U));
        ushort16 er0 = vmin((ushort16)((ushort16)vshiftr((ushort16)(lr0 + (ushort16)2U), (unsigned char)2U) +
                                       (ushort16)xm6_sqrdmulh_v(bh0, (short16)lr0)), (ushort16)32767U);
        uint8 p0 = vintrasum(sum2, er0);
        uint8 avg;
        if (y2) {
            uchar32 y2_32 = *(const uchar32 *)(y2 + boff);
            uchar32 y3_32 = *(const uchar32 *)(y3 + boff);
            uchar32 ys1   = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y2_32, y2_32, even_idx), (uchar32)vperm(y2_32, y2_32, odd_idx)),
                                         xm6_urhadd_u8((uchar32)vperm(y3_32, y3_32, even_idx), (uchar32)vperm(y3_32, y3_32, odd_idx)));
            ushort16 lr1  = xm6_knot16_lin_16px(ys1, lin_base, lin_slp);
            short16  bh1  = vpld(boost_u16, vshiftr(lr1, (unsigned char)9U));
            ushort16 er1  = vmin((ushort16)((ushort16)vshiftr((ushort16)(lr1 + (ushort16)2U), (unsigned char)2U) +
                                            (ushort16)xm6_sqrdmulh_v(bh1, (short16)lr1)), (ushort16)32767U);
            uint8 p1 = vintrasum(sum2, er1);
            avg = (uint8)vshiftr((uint8)(p0 + p1 + (uint8)1U), (unsigned char)2U);
        } else {
            avg = (uint8)vshiftr((uint8)(p0 + (uint8)1U), (unsigned char)1U);
        }
        *(ushort8 *)(gr_out + chunk * 8U) = vcast(satu, avg);
    }
}

static XM6_NOINLINE void live_s1_rowpair_slow_256(const uint8_t * XM6_RESTRICT y0, const uint8_t * XM6_RESTRICT y1, const uint8_t * XM6_RESTRICT c0,
                                                  const uint8_t * XM6_RESTRICT y2, const uint8_t * XM6_RESTRICT y3, const uint8_t * XM6_RESTRICT c1,
                                                  const int16_t * XM6_RESTRICT boost_u16,
                                                  short c_neu, short c_src,
                                                  uint16_t * XM6_RESTRICT gr_out, uint16_t * XM6_RESTRICT gg_out, uint16_t * XM6_RESTRICT gb_out,
                                                  uint8_t * XM6_RESTRICT r256_out, uint8_t * XM6_RESTRICT g256_out, uint8_t * XM6_RESTRICT b256_out,
                                                  uint32_t slow_mask)
{
    const Xm6ConstPool *cp  = xm6_cp_ptr();
    const ushort16 lin_base = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp  = *(const uchar32  *)cp->lin_slp;
    const uchar32  even_idx = *(const uchar32  *)cp->even16;
    const uchar32  odd_idx  = *(const uchar32  *)cp->odd16;
    while (slow_mask != 0U) {
        uint32_t chunk = ctz32_portable(slow_mask);
        slow_mask &= slow_mask - 1U;
        uint32_t boff = chunk << 5;
        uint32_t gx0  = chunk << 3;

        uchar32 y0_32 = *(const uchar32 *)(y0 + boff);
        uchar32 y1_32 = *(const uchar32 *)(y1 + boff);
        uchar32 c0_32 = *(const uchar32 *)(c0 + boff);

        uchar32 ys0 = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y0_32, y0_32, even_idx), (uchar32)vperm(y0_32, y0_32, odd_idx)),
                                   xm6_urhadd_u8((uchar32)vperm(y1_32, y1_32, even_idx), (uchar32)vperm(y1_32, y1_32, odd_idx)));
        uchar32 cb0 = (uchar32)vperm(c0_32, c0_32, even_idx);
        uchar32 cr0 = (uchar32)vperm(c0_32, c0_32, odd_idx);

        ushort16 er0, eg0, eb0;
        uchar32 r0_v = (uchar32)0U, g0_v = (uchar32)0U, b0_v = (uchar32)0U;
        xm6_live_s1_energy_16(ys0, cb0, cr0, boost_u16, lin_base, lin_slp, c_neu, c_src, er0, eg0, eb0, r0_v, g0_v, b0_v);

        uint8 p0r = vintrasum(sum2, er0);
        uint8 p0g = vintrasum(sum2, eg0);
        uint8 p0b = vintrasum(sum2, eb0);
        uint8 r0s = vintrasum(sum2, (ushort16)vcast(r0_v.lo));
        uint8 g0s = vintrasum(sum2, (ushort16)vcast(g0_v.lo));
        uint8 b0s = vintrasum(sum2, (ushort16)vcast(b0_v.lo));

        uint8 ar, ag, ab, rr, gg, bb;
        if (__builtin_expect(y2 != NULL, 1)) {
            uchar32 y2_32 = *(const uchar32 *)(y2 + boff);
            uchar32 y3_32 = *(const uchar32 *)(y3 + boff);
            uchar32 c1_32 = *(const uchar32 *)(c1 + boff);
            uchar32 ys1 = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y2_32, y2_32, even_idx), (uchar32)vperm(y2_32, y2_32, odd_idx)),
                                       xm6_urhadd_u8((uchar32)vperm(y3_32, y3_32, even_idx), (uchar32)vperm(y3_32, y3_32, odd_idx)));
            uchar32 cb1 = (uchar32)vperm(c1_32, c1_32, even_idx);
            uchar32 cr1 = (uchar32)vperm(c1_32, c1_32, odd_idx);
            ushort16 er1, eg1, eb1;
            uchar32 r1_v = (uchar32)0U, g1_v = (uchar32)0U, b1_v = (uchar32)0U;
            xm6_live_s1_energy_16(ys1, cb1, cr1, boost_u16, lin_base, lin_slp, c_neu, c_src, er1, eg1, eb1, r1_v, g1_v, b1_v);
            uint8 p1r = vintrasum(sum2, er1);
            uint8 p1g = vintrasum(sum2, eg1);
            uint8 p1b = vintrasum(sum2, eb1);
            uint8 r1s = vintrasum(sum2, (ushort16)vcast(r1_v.lo));
            uint8 g1s = vintrasum(sum2, (ushort16)vcast(g1_v.lo));
            uint8 b1s = vintrasum(sum2, (ushort16)vcast(b1_v.lo));
            ar = (uint8)vshiftr((uint8)((p0r & (uint8)0xFFFFU) + (p1r & (uint8)0xFFFFU) + (uint8)1U), (unsigned char)2U);
            ag = (uint8)vshiftr((uint8)((p0g & (uint8)0xFFFFU) + (p1g & (uint8)0xFFFFU) + (uint8)1U), (unsigned char)2U);
            ab = (uint8)vshiftr((uint8)((p0b & (uint8)0xFFFFU) + (p1b & (uint8)0xFFFFU) + (uint8)1U), (unsigned char)2U);
            rr = (uint8)vshiftr((uint8)(r0s + r1s + (uint8)2U), (unsigned char)2U);
            gg = (uint8)vshiftr((uint8)(g0s + g1s + (uint8)2U), (unsigned char)2U);
            bb = (uint8)vshiftr((uint8)(b0s + b1s + (uint8)2U), (unsigned char)2U);
        } else {
            ar = (uint8)vshiftr((uint8)((p0r & (uint8)0xFFFFU) + (uint8)1U), (unsigned char)1U);
            ag = (uint8)vshiftr((uint8)((p0g & (uint8)0xFFFFU) + (uint8)1U), (unsigned char)1U);
            ab = (uint8)vshiftr((uint8)((p0b & (uint8)0xFFFFU) + (uint8)1U), (unsigned char)1U);
            rr = (uint8)vshiftr((uint8)(r0s + (uint8)1U), (unsigned char)1U);
            gg = (uint8)vshiftr((uint8)(g0s + (uint8)1U), (unsigned char)1U);
            bb = (uint8)vshiftr((uint8)(b0s + (uint8)1U), (unsigned char)1U);
        }

        *(ushort8 *)(gr_out + gx0) = vcast(satu, ar);
        *(ushort8 *)(gg_out + gx0) = vcast(satu, ag);
        *(ushort8 *)(gb_out + gx0) = vcast(satu, ab);
        ushort16 r16_t = (ushort16)0U; r16_t.lo = vcast(satu, rr);
        ushort16 g16_t = (ushort16)0U; g16_t.lo = vcast(satu, gg);
        ushort16 b16_t = (ushort16)0U; b16_t.lo = vcast(satu, bb);
        uchar16 rb = vcast(satu, r16_t);
        uchar16 gb = vcast(satu, g16_t);
        uchar16 bbv = vcast(satu, b16_t);
        /* Safe 8-byte write so adjacent fast-path chunks are NOT overwritten! */
        *(uint64_t *)(r256_out + gx0) = *(const uint64_t *)&rb;
        *(uint64_t *)(g256_out + gx0) = *(const uint64_t *)&gb;
        *(uint64_t *)(b256_out + gx0) = *(const uint64_t *)&bbv;
    }
}

/* Zero-extract, vector-store Live Stage 1 rowpair (32 chunks x 8 cells = 256 cells) */
static XM6_NOINLINE void live_s1_rowpair_256(const uint8_t * y0, const uint8_t * y1, const uint8_t * c0,
                                             const uint8_t * y2, const uint8_t * y3, const uint8_t * c1,
                                             const int16_t * XM6_RESTRICT boost_u16,
                                             uint16_t * XM6_RESTRICT gr_out, uint16_t * XM6_RESTRICT gg_out, uint16_t * XM6_RESTRICT gb_out,
                                             uint8_t * XM6_RESTRICT r256_out, uint8_t * XM6_RESTRICT g256_out, uint8_t * XM6_RESTRICT b256_out,
                                             uint32_t * XM6_RESTRICT c_edge_mask_out, uint32_t * XM6_RESTRICT y_edge_mask_out,
                                             uint32_t monochrome,
                                             uint32_t neu_q8, uint32_t skip_srgb_thr)
{
    if (__builtin_expect(monochrome != 0U, 0)) {
        *c_edge_mask_out = 0U;
        *y_edge_mask_out = 0U;
        live_s1_rowpair_mono_256(y0, y1, y2, y3, boost_u16, gr_out);
        return;
    }
    const uint8_t *y2_in = (y2 != NULL) ? y2 : y0;
    const uint8_t *y3_in = (y2 != NULL) ? y3 : y1;
    const uint8_t *c1_in = (y2 != NULL) ? c1 : c0;
    const short c_neu = hdf_live_q15_from_q8(neu_q8);
    const short c_src = hdf_live_q15_from_q8((neu_q8 < 256U) ? (256U - neu_q8) : 0U);

    const Xm6ConstPool *cp  = xm6_cp_ptr();
    const ushort16 lin_base = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp  = *(const uchar32  *)cp->lin_slp;
    const uchar32  even_idx = *(const uchar32  *)cp->even16;
    const uchar32  odd_idx  = *(const uchar32  *)cp->odd16;
    const uchar32  red4     = *(const uchar32  *)cp->red4;
    const uchar32  red2     = *(const uchar32  *)cp->red2;
    const uchar32  red1     = *(const uchar32  *)cp->red1;
    const short16  b0       = *(const short16  *)(boost_u16 +  0U);
    const short16  b1       = *(const short16  *)(boost_u16 + 16U);
    const short16  b2       = *(const short16  *)(boost_u16 + 32U);
    const short16  b3       = *(const short16  *)(boost_u16 + 48U);
    uint32_t c_mask = 0U, y_mask = 0U, slow_mask = 0U;

    /* Pass A: Full 16-cell (64 px) vector width, ZERO scalar max loops, ZERO slow-path branches! */
    for (uint32_t pair = 0U; pair < HDF_LIVE_GW / 16U; ++pair) {
        uint32_t boff = pair << 6;
        uint32_t gx0  = pair << 4;

        uchar32 y0a = *(const uchar32 *)(y0 + boff);
        uchar32 y0b = *(const uchar32 *)(y0 + boff + 32U);
        uchar32 y1a = *(const uchar32 *)(y1 + boff);
        uchar32 y1b = *(const uchar32 *)(y1 + boff + 32U);
        uchar32 c0a = *(const uchar32 *)(c0 + boff);
        uchar32 c0b = *(const uchar32 *)(c0 + boff + 32U);
        uchar32 y2a = *(const uchar32 *)(y2_in + boff);
        uchar32 y2b = *(const uchar32 *)(y2_in + boff + 32U);
        uchar32 y3a = *(const uchar32 *)(y3_in + boff);
        uchar32 y3b = *(const uchar32 *)(y3_in + boff + 32U);
        uchar32 c1a = *(const uchar32 *)(c1_in + boff);
        uchar32 c1b = *(const uchar32 *)(c1_in + boff + 32U);

        /* 32 2x2-subsampled Y/Cb/Cr values for 16 cells in ONE full uchar32! */
        uchar32 ys0 = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y0a, y0b, even_idx), (uchar32)vperm(y0a, y0b, odd_idx)),
                                   xm6_urhadd_u8((uchar32)vperm(y1a, y1b, even_idx), (uchar32)vperm(y1a, y1b, odd_idx)));
        uchar32 ys1 = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y2a, y2b, even_idx), (uchar32)vperm(y2a, y2b, odd_idx)),
                                   xm6_urhadd_u8((uchar32)vperm(y3a, y3b, even_idx), (uchar32)vperm(y3a, y3b, odd_idx)));
        uchar32 cb0 = (uchar32)vperm(c0a, c0b, even_idx);
        uchar32 cr0 = (uchar32)vperm(c0a, c0b, odd_idx);
        uchar32 cb1 = (uchar32)vperm(c1a, c1b, even_idx);
        uchar32 cr1 = (uchar32)vperm(c1a, c1b, odd_idx);

        uchar32 ys0_e = (uchar32)vperm(ys0, ys0, even_idx);
        uchar32 ys0_o = (uchar32)vperm(ys0, ys0, odd_idx);
        uchar32 ys1_e = (uchar32)vperm(ys1, ys1, even_idx);
        uchar32 ys1_o = (uchar32)vperm(ys1, ys1, odd_idx);
        uchar32 cb0_e = (uchar32)vperm(cb0, cb0, even_idx);
        uchar32 cb0_o = (uchar32)vperm(cb0, cb0, odd_idx);
        uchar32 cb1_e = (uchar32)vperm(cb1, cb1, even_idx);
        uchar32 cb1_o = (uchar32)vperm(cb1, cb1, odd_idx);
        uchar32 cr0_e = (uchar32)vperm(cr0, cr0, even_idx);
        uchar32 cr0_o = (uchar32)vperm(cr0, cr0, odd_idx);
        uchar32 cr1_e = (uchar32)vperm(cr1, cr1, even_idx);
        uchar32 cr1_o = (uchar32)vperm(cr1, cr1, odd_idx);

        uchar32 ymin_v  = vmin(vmin(ys0_e, ys0_o), vmin(ys1_e, ys1_o));
        uchar32 ymax_v  = vmax(vmax(ys0_e, ys0_o), vmax(ys1_e, ys1_o));
        uchar32 cbmin_v = vmin(vmin(cb0_e, cb0_o), vmin(cb1_e, cb1_o));
        uchar32 cbmax_v = vmax(vmax(cb0_e, cb0_o), vmax(cb1_e, cb1_o));
        uchar32 crmin_v = vmin(vmin(cr0_e, cr0_o), vmin(cr1_e, cr1_o));
        uchar32 crmax_v = vmax(vmax(cr0_e, cr0_o), vmax(cr1_e, cr1_o));

        uchar32 y_span_v = ymax_v - ymin_v;
        uchar32 c_span_v = vmax((uchar32)(cbmax_v - cbmin_v), (uchar32)(crmax_v - crmin_v));
        uchar32 sat_v    = vmax(vmax(vabssub(cbmax_v, (unsigned char)128U), vabssub(cbmin_v, (unsigned char)128U)),
                                vmax(vabssub(crmax_v, (unsigned char)128U), vabssub(crmin_v, (unsigned char)128U)));

        uint32_t y_gt48   = vcmp(gt, y_span_v, (unsigned char)48U);
        uint32_t c_gt16   = vcmp(gt, c_span_v, (unsigned char)16U);
        uint32_t sat_gt16 = vcmp(gt, sat_v,    (unsigned char)16U);
        uint32_t y_gt40   = vcmp(gt, y_span_v, (unsigned char)40U);

        uint32_t c_lo   = pair << 1;
        uint32_t bit_lo = 1U << c_lo;
        uint32_t bit_hi = bit_lo << 1;
        uint32_t y48_lo = ((y_gt48 & 0x00FFU) != 0U) ? 1U : 0U;
        uint32_t y48_hi = ((y_gt48 & 0xFF00U) != 0U) ? 1U : 0U;
        uint32_t c16_lo = ((c_gt16 & 0x00FFU) != 0U) ? 1U : 0U;
        uint32_t c16_hi = ((c_gt16 & 0xFF00U) != 0U) ? 1U : 0U;
        uint32_t s16_lo = ((sat_gt16 & 0x00FFU) != 0U) ? 1U : 0U;
        uint32_t s16_hi = ((sat_gt16 & 0xFF00U) != 0U) ? 1U : 0U;

        y_mask |= y48_lo ? bit_lo : 0U;
        y_mask |= y48_hi ? bit_hi : 0U;
        c_mask |= (c16_lo | (y48_lo & s16_lo)) ? bit_lo : 0U;
        c_mask |= (c16_hi | (y48_hi & s16_hi)) ? bit_hi : 0U;

        /* 100% branchless 3-step vector max -> unlocks full Clang SWP on Pass A! */
        uchar32 ym4 = vmax(ymax_v, (uchar32)vperm(ymax_v, ymax_v, red4));
        uchar32 sm4 = vmax(sat_v,  (uchar32)vperm(sat_v,  sat_v,  red4));
        uchar32 ym2 = vmax(ym4,    (uchar32)vperm(ym4,    ym4,    red2));
        uchar32 sm2 = vmax(sm4,    (uchar32)vperm(sm4,    sm4,    red2));
        uchar32 ym1 = vmax(ym2,    (uchar32)vperm(ym2,    ym2,    red1));
        uchar32 sm1 = vmax(sm2,    (uchar32)vperm(sm2,    sm2,    red1));
        uint32_t edge_16 = (y_gt40 | c_gt16);
        uint32_t e_lo = ((edge_16 & 0x00FFU) != 0U) & (((uint32_t)ym1[0] + 2U * (uint32_t)sm1[0]) > skip_srgb_thr);
        uint32_t e_hi = ((edge_16 & 0xFF00U) != 0U) & (((uint32_t)ym1[8] + 2U * (uint32_t)sm1[8]) > skip_srgb_thr);
        slow_mask |= e_lo ? bit_lo : 0U;
        slow_mask |= e_hi ? bit_hi : 0U;

        /* Fast-path 16 cells at FULL vector width! */
        short16 y256_s  = vshiftr((short16)((short16)vcast(ys0_e.lo) + (short16)vcast(ys0_o.lo) +
                                            (short16)vcast(ys1_e.lo) + (short16)vcast(ys1_o.lo) + (short16)2), (unsigned char)2U);
        short16 cb256_s = vshiftr((short16)((short16)vcast(cb0_e.lo) + (short16)vcast(cb0_o.lo) +
                                            (short16)vcast(cb1_e.lo) + (short16)vcast(cb1_o.lo) + (short16)2), (unsigned char)2U);
        short16 cr256_s = vshiftr((short16)((short16)vcast(cr0_e.lo) + (short16)vcast(cr0_o.lo) +
                                            (short16)vcast(cr1_e.lo) + (short16)vcast(cr1_o.lo) + (short16)2), (unsigned char)2U);

        short16 cb  = cb256_s - (short16)128;
        short16 crv = cr256_s - (short16)128;
        short16 dr  = crv + xm6_sqrdmulh_s(crv, (short)(103 << 7));
        short16 db  = cb  + xm6_sqrdmulh_s(cb,  (short)(198 << 7));
        short16 dg  = -(xm6_sqrdmulh_s(cb, (short)(88 << 7)) + xm6_sqrdmulh_s(crv, (short)(183 << 7)));
        short16 vr  = vclip((short16)(y256_s + dr), (short)0, (short)255);
        short16 vg  = vclip((short16)(y256_s + dg), (short)0, (short)255);
        short16 vb  = vclip((short16)(y256_s + db), (short)0, (short)255);

        uchar32 r32 = (uchar32)0U, g32 = (uchar32)0U, b32 = (uchar32)0U;
        r32.lo = vcast(satu, vr);
        g32.lo = vcast(satu, vg);
        b32.lo = vcast(satu, vb);
        *(uchar16 *)(r256_out + gx0) = r32.lo;
        *(uchar16 *)(g256_out + gx0) = g32.lo;
        *(uchar16 *)(b256_out + gx0) = b32.lo;

        ushort16 lr = xm6_knot16_lin_16px(r32, lin_base, lin_slp);
        ushort16 lg = xm6_knot16_lin_16px(g32, lin_base, lin_slp);
        ushort16 lb = xm6_knot16_lin_16px(b32, lin_base, lin_slp);

        /* Branchless 3-cycle boost64 (exact for rgb <= skip_srgb_thr too since boost[0..bidx(thr)] == 0!) */
        ushort16 lmax = vmax(vmax(lr, lg), lb);
        short16 llum_s = vaddsats16(
            vaddsats16(xm6_sqrdmulh_s((short16)lr, (short)(77 << 7)),
                       xm6_sqrdmulh_s((short16)lg, (short)(150 << 7))),
            xm6_sqrdmulh_s((short16)lb, (short)(29 << 7)));
        ushort16 ldrv = vmax((ushort16)llum_s, (ushort16)(lmax - (ushort16)vshiftr(lmax, (unsigned char)3U)));
        short16 bh = xm6_boost64_lookup_16((ushort16)vshiftr(ldrv, (unsigned char)9U), b0, b1, b2, b3);
        short16 nt = xm6_sqrdmulh_s((short16)ldrv, c_neu);
        short16 mr = vaddsats16(xm6_sqrdmulh_s((short16)lr, c_src), nt);
        short16 mg = vaddsats16(xm6_sqrdmulh_s((short16)lg, c_src), nt);
        short16 mb = vaddsats16(xm6_sqrdmulh_s((short16)lb, c_src), nt);
        const ushort16 v32767 = (ushort16)32767U;
        *(ushort16 *)(gr_out + gx0) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lr + (ushort16)2U), (unsigned char)2U) + (ushort16)xm6_sqrdmulh_v(bh, mr)), v32767);
        *(ushort16 *)(gg_out + gx0) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lg + (ushort16)2U), (unsigned char)2U) + (ushort16)xm6_sqrdmulh_v(bh, mg)), v32767);
        *(ushort16 *)(gb_out + gx0) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lb + (ushort16)2U), (unsigned char)2U) + (ushort16)xm6_sqrdmulh_v(bh, mb)), v32767);
    }

    if (__builtin_expect(slow_mask != 0U, 0)) {
        live_s1_rowpair_slow_256(y0, y1, c0, y2, y3, c1, boost_u16, c_neu, c_src,
                                 gr_out, gg_out, gb_out, r256_out, g256_out, b256_out, slow_mask);
    }
    *c_edge_mask_out = c_mask;
    *y_edge_mask_out = y_mask;
}

static XM6_NOINLINE void live_ds2x2_u16(const uint16_t * XM6_RESTRICT src, uint32_t sw, uint32_t sh,
                                        uint16_t * XM6_RESTRICT dst, uint32_t dw, uint32_t dh)
{
    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 even_idx = *(const uchar32 *)cp->even16;
    const uchar32 odd_idx  = *(const uchar32 *)cp->odd16;
    for (uint32_t y = 0U; y < dh; ++y) {
        uint32_t y0 = 2U * y;
        uint32_t y1 = (y0 + 1U < sh) ? (y0 + 1U) : (sh - 1U);
        const uint16_t * XM6_RESTRICT r0 = src + (size_t)y0 * sw;
        const uint16_t * XM6_RESTRICT r1 = src + (size_t)y1 * sw;
        uint16_t * XM6_RESTRICT out = dst + (size_t)y * dw;
        for (uint32_t x = 0U; x < dw; x += 16U) {
            ushort16 r0a = *(const ushort16 *)(r0 + 2U * x);
            ushort16 r0b = *(const ushort16 *)(r0 + 2U * x + 16U);
            ushort16 r1a = *(const ushort16 *)(r1 + 2U * x);
            ushort16 r1b = *(const ushort16 *)(r1 + 2U * x + 16U);
            ushort16 h0 = xm6_urhadd_u16_q15((ushort16)vperm(r0a, r0b, even_idx), (ushort16)vperm(r0a, r0b, odd_idx));
            ushort16 h1 = xm6_urhadd_u16_q15((ushort16)vperm(r1a, r1b, even_idx), (ushort16)vperm(r1a, r1b, odd_idx));
            *(ushort16 *)(out + x) = xm6_uhadd_u16_q15(h0, h1);
        }
    }
}

static inline ushort16 live_sym5_16(ushort16 l2, ushort16 l1, ushort16 c, ushort16 r1, ushort16 r2)
{
    ushort16 t0 = xm6_uhadd_u16_q15(xm6_urhadd_u16_q15(l2, r2), c);
    ushort16 t1 = xm6_urhadd_u16_q15(l1, r1);
    return xm6_urhadd_u16_q15(t0, t1);
}

static inline ushort16 live_sym3_16(ushort16 l1, ushort16 c, ushort16 r1)
{
    return xm6_uhadd_u16_q15(c, xm6_urhadd_u16_q15(l1, r1));
}

/* Fused 1-load/1-store in-place 2D sym53 blur (ZERO copy, ZERO ring buffer, ZERO bank conflicts!) */
static XM6_NOINLINE void live_blur_sym53_2d(uint16_t * XM6_RESTRICT grid,
                                            uint32_t w, uint32_t h)
{
    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 sh_m2 = *(const uchar32 *)cp->sh_m2;
    const uchar32 sh_m1 = *(const uchar32 *)cp->sh_m1;
    const uchar32 sh_p1 = *(const uchar32 *)cp->sh_p1;
    const uchar32 sh_p2 = *(const uchar32 *)cp->sh_p2;

    /* Fused H-pass: 2-row parallel 5-tap + 3-tap in-place (2x VPU ILP, 12 regs, 0 spills!) */
    uint32_t y = 0U;
    for (; y + 2U <= h; y += 2U) {
        uint16_t * XM6_RESTRICT row0 = grid + (size_t)y * w;
        uint16_t * XM6_RESTRICT row1 = row0 + w;
        ushort16 a0 = *(const ushort16 *)(row0), a1 = *(const ushort16 *)(row0 + 16U);
        ushort16 b0 = *(const ushort16 *)(row1), b1 = *(const ushort16 *)(row1 + 16U);
        ushort16 ra_p = (ushort16)row0[0], rb_p = (ushort16)row1[0];
        ushort16 pa_c = live_sym5_16((ushort16)vperm(ra_p, a0, sh_m2), (ushort16)vperm(ra_p, a0, sh_m1), a0,
                                     (ushort16)vperm(a0, a1, sh_p1),   (ushort16)vperm(a0, a1, sh_p2));
        ushort16 pb_c = live_sym5_16((ushort16)vperm(rb_p, b0, sh_m2), (ushort16)vperm(rb_p, b0, sh_m1), b0,
                                     (ushort16)vperm(b0, b1, sh_p1),   (ushort16)vperm(b0, b1, sh_p2));
        ushort16 pa_p = (ushort16)pa_c[0], pb_p = (ushort16)pb_c[0];
        ra_p = a0; ushort16 ra_c = a1;
        rb_p = b0; ushort16 rb_c = b1;

        for (uint32_t x = 16U; x + 16U < w; x += 16U) {
            ushort16 ra_n = *(const ushort16 *)(row0 + x + 16U);
            ushort16 rb_n = *(const ushort16 *)(row1 + x + 16U);
            ushort16 pa_n = live_sym5_16((ushort16)vperm(ra_p, ra_c, sh_m2), (ushort16)vperm(ra_p, ra_c, sh_m1), ra_c,
                                         (ushort16)vperm(ra_c, ra_n, sh_p1), (ushort16)vperm(ra_c, ra_n, sh_p2));
            ushort16 pb_n = live_sym5_16((ushort16)vperm(rb_p, rb_c, sh_m2), (ushort16)vperm(rb_p, rb_c, sh_m1), rb_c,
                                         (ushort16)vperm(rb_c, rb_n, sh_p1), (ushort16)vperm(rb_c, rb_n, sh_p2));
            *(ushort16 *)(row0 + x - 16U) = live_sym3_16((ushort16)vperm(pa_p, pa_c, sh_m1), pa_c, (ushort16)vperm(pa_c, pa_n, sh_p1));
            *(ushort16 *)(row1 + x - 16U) = live_sym3_16((ushort16)vperm(pb_p, pb_c, sh_m1), pb_c, (ushort16)vperm(pb_c, pb_n, sh_p1));
            ra_p = ra_c; ra_c = ra_n; pa_p = pa_c; pa_c = pa_n;
            rb_p = rb_c; rb_c = rb_n; pb_p = pb_c; pb_c = pb_n;
        }
        ushort16 ra_e = (ushort16)ra_c[15], rb_e = (ushort16)rb_c[15];
        ushort16 pa_l = live_sym5_16((ushort16)vperm(ra_p, ra_c, sh_m2), (ushort16)vperm(ra_p, ra_c, sh_m1), ra_c,
                                     (ushort16)vperm(ra_c, ra_e, sh_p1), (ushort16)vperm(ra_c, ra_e, sh_p2));
        ushort16 pb_l = live_sym5_16((ushort16)vperm(rb_p, rb_c, sh_m2), (ushort16)vperm(rb_p, rb_c, sh_m1), rb_c,
                                     (ushort16)vperm(rb_c, rb_e, sh_p1), (ushort16)vperm(rb_c, rb_e, sh_p2));
        *(ushort16 *)(row0 + w - 32U) = live_sym3_16((ushort16)vperm(pa_p, pa_c, sh_m1), pa_c, (ushort16)vperm(pa_c, pa_l, sh_p1));
        *(ushort16 *)(row1 + w - 32U) = live_sym3_16((ushort16)vperm(pb_p, pb_c, sh_m1), pb_c, (ushort16)vperm(pb_c, pb_l, sh_p1));
        *(ushort16 *)(row0 + w - 16U) = live_sym3_16((ushort16)vperm(pa_c, pa_l, sh_m1), pa_l, (ushort16)vperm(pa_l, (ushort16)pa_l[15], sh_p1));
        *(ushort16 *)(row1 + w - 16U) = live_sym3_16((ushort16)vperm(pb_c, pb_l, sh_m1), pb_l, (ushort16)vperm(pb_l, (ushort16)pb_l[15], sh_p1));
    }
    if (y < h) {
        uint16_t * XM6_RESTRICT row = grid + (size_t)y * w;
        ushort16 c0 = *(const ushort16 *)(row), c1 = *(const ushort16 *)(row + 16U);
        ushort16 r_prev = (ushort16)row[0];
        ushort16 p2_cur = live_sym5_16((ushort16)vperm(r_prev, c0, sh_m2), (ushort16)vperm(r_prev, c0, sh_m1), c0,
                                       (ushort16)vperm(c0, c1, sh_p1),     (ushort16)vperm(c0, c1, sh_p2));
        ushort16 p2_prev = (ushort16)p2_cur[0];
        r_prev = c0; ushort16 r_cur = c1;
        XM6_NO_UNROLL
        for (uint32_t x = 16U; x + 16U < w; x += 16U) {
            ushort16 r_next  = *(const ushort16 *)(row + x + 16U);
            ushort16 p2_next = live_sym5_16((ushort16)vperm(r_prev, r_cur, sh_m2), (ushort16)vperm(r_prev, r_cur, sh_m1), r_cur,
                                            (ushort16)vperm(r_cur, r_next, sh_p1), (ushort16)vperm(r_cur, r_next, sh_p2));
            *(ushort16 *)(row + x - 16U) = live_sym3_16((ushort16)vperm(p2_prev, p2_cur, sh_m1), p2_cur, (ushort16)vperm(p2_cur, p2_next, sh_p1));
            r_prev = r_cur; r_cur = r_next; p2_prev = p2_cur; p2_cur = p2_next;
        }
        ushort16 r_end = (ushort16)r_cur[15];
        ushort16 p2_last = live_sym5_16((ushort16)vperm(r_prev, r_cur, sh_m2), (ushort16)vperm(r_prev, r_cur, sh_m1), r_cur,
                                        (ushort16)vperm(r_cur, r_end, sh_p1),  (ushort16)vperm(r_cur, r_end, sh_p2));
        *(ushort16 *)(row + w - 32U) = live_sym3_16((ushort16)vperm(p2_prev, p2_cur, sh_m1), p2_cur, (ushort16)vperm(p2_cur, p2_last, sh_p1));
        *(ushort16 *)(row + w - 16U) = live_sym3_16((ushort16)vperm(p2_cur, p2_last, sh_m1), p2_last, (ushort16)vperm(p2_last, (ushort16)p2_last[15], sh_p1));
    }

    /* Fused V-pass: 2-column (32-elem) in-place sliding window (2x VPU ILP, 14 regs, 0 spills!) */
    for (uint32_t x = 0U; x < w; x += 32U) {
        uint16_t * XM6_RESTRICT c0 = grid + x;
        uint16_t * XM6_RESTRICT c1 = grid + x + 16U;
        ushort16 a0 = *(const ushort16 *)(c0), a1 = *(const ushort16 *)(c0 + (size_t)w), a2 = *(const ushort16 *)(c0 + (size_t)(2U * w));
        ushort16 b0 = *(const ushort16 *)(c1), b1 = *(const ushort16 *)(c1 + (size_t)w), b2 = *(const ushort16 *)(c1 + (size_t)(2U * w));
        ushort16 ta_cur = live_sym5_16(a0, a0, a0, a1, a2), ta_prev = ta_cur;
        ushort16 tb_cur = live_sym5_16(b0, b0, b0, b1, b2), tb_prev = tb_cur;
        ushort16 am2 = a0, am1 = a0, a_0 = a1, ap1 = a2;
        ushort16 bm2 = b0, bm1 = b0, b_0 = b1, bp1 = b2;

        for (uint32_t y = 1U; y + 2U < h; ++y) {
            size_t off_in  = (size_t)(y + 2U) * w;
            size_t off_out = (size_t)(y - 1U) * w;
            ushort16 ap2 = *(const ushort16 *)(c0 + off_in);
            ushort16 bp2 = *(const ushort16 *)(c1 + off_in);
            ushort16 ta_next = live_sym5_16(am2, am1, a_0, ap1, ap2);
            ushort16 tb_next = live_sym5_16(bm2, bm1, b_0, bp1, bp2);
            *(ushort16 *)(c0 + off_out) = live_sym3_16(ta_prev, ta_cur, ta_next);
            *(ushort16 *)(c1 + off_out) = live_sym3_16(tb_prev, tb_cur, tb_next);
            am2 = am1; am1 = a_0; a_0 = ap1; ap1 = ap2; ta_prev = ta_cur; ta_cur = ta_next;
            bm2 = bm1; bm1 = b_0; b_0 = bp1; bp1 = bp2; tb_prev = tb_cur; tb_cur = tb_next;
        }
        {
            ushort16 ta_next = live_sym5_16(am2, am1, a_0, ap1, ap1);
            ushort16 tb_next = live_sym5_16(bm2, bm1, b_0, bp1, bp1);
            *(ushort16 *)(c0 + (size_t)(h - 3U) * w) = live_sym3_16(ta_prev, ta_cur, ta_next);
            *(ushort16 *)(c1 + (size_t)(h - 3U) * w) = live_sym3_16(tb_prev, tb_cur, tb_next);
            am2 = am1; am1 = a_0; a_0 = ap1; ta_prev = ta_cur; ta_cur = ta_next;
            bm2 = bm1; bm1 = b_0; b_0 = bp1; tb_prev = tb_cur; tb_cur = tb_next;
        }
        {
            ushort16 ta_next = live_sym5_16(am2, am1, a_0, ap1, ap1);
            ushort16 tb_next = live_sym5_16(bm2, bm1, b_0, bp1, bp1);
            *(ushort16 *)(c0 + (size_t)(h - 2U) * w) = live_sym3_16(ta_prev, ta_cur, ta_next);
            *(ushort16 *)(c1 + (size_t)(h - 2U) * w) = live_sym3_16(tb_prev, tb_cur, tb_next);
            ta_prev = ta_cur; ta_cur = ta_next;
            tb_prev = tb_cur; tb_cur = tb_next;
        }
        *(ushort16 *)(c0 + (size_t)(h - 1U) * w) = live_sym3_16(ta_prev, ta_cur, ta_cur);
        *(ushort16 *)(c1 + (size_t)(h - 1U) * w) = live_sym3_16(tb_prev, tb_cur, tb_cur);
    }
}

static XM6_NOINLINE void live_blur_box16_1pass(uint16_t * XM6_RESTRICT grid,
                                               uint16_t * XM6_RESTRICT tmp_grid,
                                               int16_t * XM6_RESTRICT htmp,
                                               uint32_t w, uint32_t h, uint32_t r)
{
    uint32_t kt   = 2U * r + 1U;
    int16_t inv_k = (int16_t)xm6_udiv32(32767U, kt);
    for (uint32_t y = 0U; y < h; ++y) {
        const uint16_t * XM6_RESTRICT row = grid + (size_t)y * w;
        uint16_t * XM6_RESTRICT dst_row   = tmp_grid + (size_t)y * w;
        for (uint32_t x = 0U; x < w; x += 16U) {
            *(short16 *)(htmp + 8U + x) = xm6_sqrdmulh_s(*(const short16 *)(row + x), inv_k);
        }
        int16_t first = htmp[8U], last = htmp[8U + w - 1U];
        *(short8  *)(htmp)          = (short8)first;
        *(short16 *)(htmp + 8U + w) = (short16)last;

        const int16_t * XM6_RESTRICT base = htmp + 8U - r;
        XM6_NO_UNROLL
        for (uint32_t x = 0U; x < w; x += 16U) {
            const int16_t *p0 = base + x;
            short16 acc = (*(const short16 *)(p0 + 0) + *(const short16 *)(p0 + 1)) +
                          (*(const short16 *)(p0 + 2) + *(const short16 *)(p0 + 3)) +
                           *(const short16 *)(p0 + 4);
            XM6_NO_UNROLL
            for (uint32_t t = 5U; t < kt; t += 2U) {
                acc = acc + (*(const short16 *)(p0 + t) + *(const short16 *)(p0 + t + 1));
            }
            *(short16 *)(dst_row + x) = xm6_sqrdmulh_s(acc, inv_k);
        }
    }

    /* 3-phase branchless 32-element strip V-blur (2 register accumulators, ZERO clamping branches!) */
    for (uint32_t x = 0U; x < w; x += 32U) {
        const uint16_t * XM6_RESTRICT tc = tmp_grid + x;
        uint16_t * XM6_RESTRICT gc       = grid + x;

        short16 r0_0 = *(const short16 *)(tc +  0U);
        short16 r0_1 = *(const short16 *)(tc + 16U);

        short16 s0 = r0_0, s1 = r0_1;
        XM6_NO_VEC_UNROLL
        for (uint32_t d = 1U; d <= r; ++d) {
            const uint16_t *pr = tc + (size_t)d * w;
            s0 = s0 + r0_0 + *(const short16 *)(pr +  0U);
            s1 = s1 + r0_1 + *(const short16 *)(pr + 16U);
        }
        *(short16 *)(gc +  0U) = s0;
        *(short16 *)(gc + 16U) = s1;

        /* Phase 1: y = 1 .. r (leave = row 0 in register!) */
        XM6_NO_UNROLL
        for (uint32_t y = 1U; y <= r; ++y) {
            const uint16_t *en = tc + (size_t)(y + r) * w;
            uint16_t *dst      = gc + (size_t)y * w;
            s0 = s0 + *(const short16 *)(en +  0U) - r0_0;
            s1 = s1 + *(const short16 *)(en + 16U) - r0_1;
            *(short16 *)(dst +  0U) = s0;
            *(short16 *)(dst + 16U) = s1;
        }

        /* Phase 2: y = r + 1 .. h - 1 - r (interior, ZERO clamping!) */
        uint32_t y_mid_end = h - r;
        for (uint32_t y = r + 1U; y < y_mid_end; ++y) {
            const uint16_t *en = tc + (size_t)(y + r) * w;
            const uint16_t *lv = tc + (size_t)(y - 1U - r) * w;
            uint16_t *dst      = gc + (size_t)y * w;
            s0 = s0 + *(const short16 *)(en +  0U) - *(const short16 *)(lv +  0U);
            s1 = s1 + *(const short16 *)(en + 16U) - *(const short16 *)(lv + 16U);
            *(short16 *)(dst +  0U) = s0;
            *(short16 *)(dst + 16U) = s1;
        }

        /* Phase 3: y = h - r .. h - 1 (enter = row h - 1 in register!) */
        const uint16_t *last_r = tc + (size_t)(h - 1U) * w;
        short16 rl_0 = *(const short16 *)(last_r +  0U);
        short16 rl_1 = *(const short16 *)(last_r + 16U);
        XM6_NO_UNROLL
        for (uint32_t y = y_mid_end; y < h; ++y) {
            const uint16_t *lv = tc + (size_t)(y - 1U - r) * w;
            uint16_t *dst      = gc + (size_t)y * w;
            s0 = s0 + rl_0 - *(const short16 *)(lv +  0U);
            s1 = s1 + rl_1 - *(const short16 *)(lv + 16U);
            *(short16 *)(dst +  0U) = s0;
            *(short16 *)(dst + 16U) = s1;
        }
    }
}

static XM6_NOINLINE void live_vlerp_q13_padded(const uint16_t * XM6_RESTRICT r0,
                                               const uint16_t * XM6_RESTRICT r1,
                                               int16_t * XM6_RESTRICT buf_with_pad,
                                               uint32_t sw, uint32_t fy_q8)
{
    int16_t * XM6_RESTRICT out = buf_with_pad + 8U;
    short16 fy15 = (short16)(int16_t)(fy_q8 << 7);
    ushort16 v0 = xm6_lerp_q15(*(const ushort16 *)(r0 +  0U), *(const ushort16 *)(r1 +  0U), fy15);
    ushort16 v1 = xm6_lerp_q15(*(const ushort16 *)(r0 + 16U), *(const ushort16 *)(r1 + 16U), fy15);
    ushort16 v2 = xm6_lerp_q15(*(const ushort16 *)(r0 + 32U), *(const ushort16 *)(r1 + 32U), fy15);
    ushort16 v3 = xm6_lerp_q15(*(const ushort16 *)(r0 + 48U), *(const ushort16 *)(r1 + 48U), fy15);
    *(ushort16 *)(out +  0U) = v0;
    *(ushort16 *)(out + 16U) = v1;
    *(ushort16 *)(out + 32U) = v2;
    *(ushort16 *)(out + 48U) = v3;
    ushort16 vlast = v3;
    if (sw > 64U) {
        ushort16 v4 = xm6_lerp_q15(*(const ushort16 *)(r0 +  64U), *(const ushort16 *)(r1 +  64U), fy15);
        ushort16 v5 = xm6_lerp_q15(*(const ushort16 *)(r0 +  80U), *(const ushort16 *)(r1 +  80U), fy15);
        ushort16 v6 = xm6_lerp_q15(*(const ushort16 *)(r0 +  96U), *(const ushort16 *)(r1 +  96U), fy15);
        ushort16 v7 = xm6_lerp_q15(*(const ushort16 *)(r0 + 112U), *(const ushort16 *)(r1 + 112U), fy15);
        *(ushort16 *)(out +  64U) = v4;
        *(ushort16 *)(out +  80U) = v5;
        *(ushort16 *)(out +  96U) = v6;
        *(ushort16 *)(out + 112U) = v7;
        vlast = v7;
    }
    out[-1] = (int16_t)v0[0];
    *(short8 *)(out + sw) = (short8)(int16_t)vlast[15];
}

static XM6_NOINLINE void live_s2_blend_k_row_256(uint16_t * XM6_RESTRICT row0,
                                                 const int16_t * XM6_RESTRICT vrow1_padded,
                                                 const int16_t * XM6_RESTRICT vrow2_padded,
                                                 int16_t w1k, int16_t w2k, int16_t w3k)
{
    const int16_t * XM6_RESTRICT vr1 = vrow1_padded + 8U;
    const int16_t * XM6_RESTRICT vr2 = vrow2_padded + 8U;
    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 idx_c1 = *(const uchar32 *)cp->live_s2_cur1;
    const uchar32 idx_n1 = *(const uchar32 *)cp->live_s2_nbr1;
    const uchar32 idx_a2 = *(const uchar32 *)cp->live_s2_a2;
    const uchar32 idx_b2 = *(const uchar32 *)cp->live_s2_b2;
    const short16 w4v    = *(const short16 *)cp->w4_vec;

    for (uint32_t x = 0U; x < HDF_LIVE_GW; x += 16U) {
        ushort16 v1_win = *(const ushort16 *)(vr1 + (int32_t)(x >> 1) - 1);
        ushort16 cur1   = (ushort16)vperm(v1_win, v1_win, idx_c1);
        ushort16 nbr1   = (ushort16)vperm(v1_win, v1_win, idx_n1);
        short16  s2     = (short16)xm6_urhadd_u16_q15(cur1, xm6_uhadd_u16_q15(cur1, nbr1));

        ushort16 v2_win = *(const ushort16 *)(vr2 + (int32_t)(x >> 2) - 1);
        ushort16 a2     = (ushort16)vperm(v2_win, v2_win, idx_a2);
        ushort16 b2     = (ushort16)vperm(v2_win, v2_win, idx_b2);
        short16  s3     = (short16)xm6_lerp_q15(a2, b2, w4v);

        short16 a = *(const short16 *)(row0 + x);
        short16 mix = vaddsats16(
            vaddsats16(xm6_sqrdmulh_s(a, w1k), xm6_sqrdmulh_s(s2, w2k)),
            xm6_sqrdmulh_s(s3, w3k));
        *(short16 *)(row0 + x) = mix;
    }
}

static XM6_NOINLINE void live_build_channel_pyramid_idm(Xm6LiveV2IdmWs *idm, uint16_t *ext_grid,
                                                        uint32_t gh, const HdfPreset *pr,
                                                        const HdfStylePreset *sp, uint32_t level,
                                                        const HdfDmaCtx *dma)
{
    const uint32_t gw = HDF_LIVE_GW;
    const uint32_t gw1 = 128U, gh1 = (gh + 1U) >> 1;
    const uint32_t gw2 = 64U,  gh2 = (gh1 + 1U) >> 1;
    uint32_t g0_bytes = gw * gh * 2U;

    hdf_dma_1d_r(dma, idm->s2.grid_ch, (uint64_t)(uintptr_t)ext_grid, g0_bytes);

    live_ds2x2_u16(idm->s2.grid_ch, gw, gh, idm->s2.lvl1, gw1, gh1);
    live_ds2x2_u16(idm->s2.lvl1, gw1, gh1, idm->s2.lvl2, gw2, gh2);

    live_blur_sym53_2d(idm->s2.grid_ch, gw, gh);
    live_blur_box16_1pass(idm->s2.lvl1, idm->s2.box_tmp, idm->s2.htmp, gw1, gh1, sp->live_r2a);
    live_blur_box16_1pass(idm->s2.lvl1, idm->s2.box_tmp, idm->s2.htmp, gw1, gh1, sp->live_r2b);
    live_blur_box16_1pass(idm->s2.lvl2, idm->s2.box_tmp, idm->s2.htmp, gw2, gh2, sp->live_r3a);
    live_blur_box16_1pass(idm->s2.lvl2, idm->s2.box_tmp, idm->s2.htmp, gw2, gh2, sp->live_r3b);

    uint32_t wl = (level >= 1U && level <= 3U) ? (level - 1U) : 0U;
    int16_t w1k = (int16_t)(((uint32_t)sp->w[wl][0] * (uint32_t)pr->k_q12 + 4U) >> 3);
    int16_t w2k = (int16_t)(((uint32_t)sp->w[wl][1] * (uint32_t)pr->k_q12 + 4U) >> 3);
    int16_t w3k = (int16_t)(((uint32_t)sp->w[wl][2] * (uint32_t)pr->k_q12 + 4U) >> 3);

    LiveVCoordStep vc1, vc2;
    live_vcoord_init(&vc1, gh, gh1);
    live_vcoord_init(&vc2, gh, gh2);
    XM6_NO_UNROLL
    for (uint32_t y = 0U; y < gh; ++y) {
        uint32_t y1_0, y1_1, fy1, y2_0, y2_1, fy2;
        live_vcoord_next(&vc1, &y1_0, &y1_1, &fy1);
        live_vcoord_next(&vc2, &y2_0, &y2_1, &fy2);
        live_vlerp_q13_padded(idm->s2.lvl1 + (size_t)y1_0 * gw1,
                              idm->s2.lvl1 + (size_t)y1_1 * gw1,
                              idm->s2.vrow1, gw1, fy1);
        live_vlerp_q13_padded(idm->s2.lvl2 + (size_t)y2_0 * gw2,
                              idm->s2.lvl2 + (size_t)y2_1 * gw2,
                              idm->s2.vrow2, gw2, fy2);
        live_s2_blend_k_row_256(idm->s2.grid_ch + (size_t)y * gw,
                                idm->s2.vrow1, idm->s2.vrow2, w1k, w2k, w3k);
    }

    hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)ext_grid, idm->s2.grid_ch, g0_bytes);
}

static XM6_NOINLINE uint32_t live_s3_check_schroma_mask(const uint16_t * XM6_RESTRICT gr,
                                                        const uint16_t * XM6_RESTRICT gg,
                                                        const uint16_t * XM6_RESTRICT gb,
                                                        uint32_t y_check_mask)
{
    uint32_t out = 0U;
    uint32_t m = y_check_mask;
    while (m != 0U) {
        uint32_t k = ctz32_portable(m);
        m &= m - 1U;
        uint32_t off = k << 3;
        ushort16 rv = *(const ushort16 *)(gr + off);
        ushort16 gv = *(const ushort16 *)(gg + off);
        ushort16 bv = *(const ushort16 *)(gb + off);
        ushort16 mx = vmax(vmax(rv, gv), bv);
        ushort16 mn = vmin(vmin(rv, gv), bv);
        if ((vcmp(gt, (ushort16)(mx - mn), (unsigned short)384U) & 0x00FFU) != 0U) {
            out |= (1U << k);
        }
    }
    return out;
}

/* 3-Micro-Pass Zero-Spill Masked Exact Chroma (reuses 128-px pipelined xm6_comp_planar_u15!) */
static XM6_NOINLINE void live_s3_chroma_exact_masked(const uint8_t * XM6_RESTRICT y0, const uint8_t * XM6_RESTRICT y1, uint8_t * XM6_RESTRICT c0,
                                                     const uint8_t * XM6_RESTRICT y2, const uint8_t * XM6_RESTRICT y3, uint8_t * XM6_RESTRICT c1,
                                                     const uint16_t * XM6_RESTRICT gr, const uint16_t * XM6_RESTRICT gg, const uint16_t * XM6_RESTRICT gb,
                                                     Xm6LiveV2IdmWs *idm,
                                                     uint32_t mask, uint32_t lvl_idx, uint8_t * XM6_RESTRICT exact_uv_out)
{
    uint8_t  * XM6_RESTRICT ri_buf = idm->s3.ex_rgb_in[0];
    uint8_t  * XM6_RESTRICT gi_buf = idm->s3.ex_rgb_in[1];
    uint8_t  * XM6_RESTRICT bi_buf = idm->s3.ex_rgb_in[2];
    uint8_t  * XM6_RESTRICT ro_buf = idm->s3.ex_rgb_out[0];
    uint8_t  * XM6_RESTRICT go_buf = idm->s3.ex_rgb_out[1];
    uint8_t  * XM6_RESTRICT bo_buf = idm->s3.ex_rgb_out[2];
    uint16_t * XM6_RESTRICT sr_buf = idm->s3.ex_s[0];
    uint16_t * XM6_RESTRICT sg_buf = idm->s3.ex_s[1];
    uint16_t * XM6_RESTRICT sb_buf = idm->s3.ex_s[2];
    int16_t  * XM6_RESTRICT cb_buf = idm->s3.ex_cb_u;
    int16_t  * XM6_RESTRICT cr_buf = idm->s3.ex_cr_u;

    /* Pass A: Gather active chunks YCC -> packed contiguous RGB_in + S_r/g/b + Cb/Cr (3 const regs -> ZERO spills!) */
    uint32_t n_px = 0U;
    {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        const uchar32 even_idx = *(const uchar32 *)cp->even16;
        const uchar32 odd_idx  = *(const uchar32 *)cp->odd16;
        const uchar32 dup_lo   = *(const uchar32 *)cp->dup_lo16;
        uint32_t m = mask;
        {
            while (m != 0U) {
                uint32_t chunk = ctz32_portable(m);
                m &= m - 1U;
                uint32_t boff = chunk << 5;
                uint32_t goff = chunk << 3;

                ushort16 gr16 = (ushort16)vperm(*(const ushort16 *)(gr + goff), *(const ushort16 *)(gr + goff), dup_lo);
                ushort16 gg16 = (ushort16)vperm(*(const ushort16 *)(gg + goff), *(const ushort16 *)(gg + goff), dup_lo);
                ushort16 gb16 = (ushort16)vperm(*(const ushort16 *)(gb + goff), *(const ushort16 *)(gb + goff), dup_lo);
                *(ushort16 *)(sr_buf + n_px)       = gr16;
                *(ushort16 *)(sr_buf + n_px + 16U) = gr16;
                *(ushort16 *)(sg_buf + n_px)       = gg16;
                *(ushort16 *)(sg_buf + n_px + 16U) = gg16;
                *(ushort16 *)(sb_buf + n_px)       = gb16;
                *(ushort16 *)(sb_buf + n_px + 16U) = gb16;

                uchar32 y0_32 = *(const uchar32 *)(y0 + boff);
                uchar32 y1_32 = *(const uchar32 *)(y1 + boff);
                uchar32 c0_32 = *(const uchar32 *)(c0 + boff);
                uchar32 y2_32 = *(const uchar32 *)(y2 + boff);
                uchar32 y3_32 = *(const uchar32 *)(y3 + boff);
                uchar32 c1_32 = *(const uchar32 *)(c1 + boff);

                uchar32 yh0_32 = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y0_32, y0_32, even_idx), (uchar32)vperm(y0_32, y0_32, odd_idx)),
                                              xm6_urhadd_u8((uchar32)vperm(y1_32, y1_32, even_idx), (uchar32)vperm(y1_32, y1_32, odd_idx)));
                uchar32 yh1_32 = xm6_uhadd_u8(xm6_urhadd_u8((uchar32)vperm(y2_32, y2_32, even_idx), (uchar32)vperm(y2_32, y2_32, odd_idx)),
                                              xm6_urhadd_u8((uchar32)vperm(y3_32, y3_32, even_idx), (uchar32)vperm(y3_32, y3_32, odd_idx)));

                short16 cb0_u = (short16)vdeinterleave(c0_32),      cr0_u = (short16)vdeinterleave(odd, c0_32);
                short16 cb1_u = (short16)vdeinterleave(c1_32),      cr1_u = (short16)vdeinterleave(odd, c1_32);
                *(short16 *)(cb_buf + n_px)       = cb0_u;
                *(short16 *)(cb_buf + n_px + 16U) = cb1_u;
                *(short16 *)(cr_buf + n_px)       = cr0_u;
                *(short16 *)(cr_buf + n_px + 16U) = cr1_u;

                short16 cb0 = cb0_u - (short16)128, cr0 = cr0_u - (short16)128, yh0 = (short16)vcast(yh0_32.lo);
                short16 cb1 = cb1_u - (short16)128, cr1 = cr1_u - (short16)128, yh1 = (short16)vcast(yh1_32.lo);

                short16 dr0 = cr0 + xm6_sqrdmulh_s(cr0, (short)(103 << 7));
                short16 db0 = cb0 + xm6_sqrdmulh_s(cb0, (short)(198 << 7));
                short16 dg0 = -(xm6_sqrdmulh_s(cb0, (short)(88 << 7)) + xm6_sqrdmulh_s(cr0, (short)(183 << 7)));
                short16 dr1 = cr1 + xm6_sqrdmulh_s(cr1, (short)(103 << 7));
                short16 db1 = cb1 + xm6_sqrdmulh_s(cb1, (short)(198 << 7));
                short16 dg1 = -(xm6_sqrdmulh_s(cb1, (short)(88 << 7)) + xm6_sqrdmulh_s(cr1, (short)(183 << 7)));

                *(uchar32 *)(ri_buf + n_px) = xm6_pack_u16_to_u8((ushort16)vclip((short16)(yh0 + dr0), (short)0, (short)255),
                                                                 (ushort16)vclip((short16)(yh1 + dr1), (short)0, (short)255));
                *(uchar32 *)(gi_buf + n_px) = xm6_pack_u16_to_u8((ushort16)vclip((short16)(yh0 + dg0), (short)0, (short)255),
                                                                 (ushort16)vclip((short16)(yh1 + dg1), (short)0, (short)255));
                *(uchar32 *)(bi_buf + n_px) = xm6_pack_u16_to_u8((ushort16)vclip((short16)(yh0 + db0), (short)0, (short)255),
                                                                 (ushort16)vclip((short16)(yh1 + db1), (short)0, (short)255));
                n_px += 32U;
            }
        }
    }

    /* Pass B: Reuse 128-px 3-VPU-saturated xm6_comp_planar_u15 (Bank 0 -> Bank 2 -> Bank 1, ZERO spills!) */
    xm6_comp_planar_u15(ri_buf, sr_buf, idm->s3.u_tmp, ro_buf, n_px, lvl_idx);
    xm6_comp_planar_u15(gi_buf, sg_buf, idm->s3.u_tmp, go_buf, n_px, lvl_idx);
    xm6_comp_planar_u15(bi_buf, sb_buf, idm->s3.u_tmp, bo_buf, n_px, lvl_idx);

    /* Pass C: RGB delta -> CbCr scatter (ZERO const regs, ZERO spills!) */
    {
        uint32_t m = mask;
        uint32_t i = 0U;
        uint32_t off = 0U;
        {
            while (m != 0U) {
                uint32_t chunk = ctz32_portable(m);
                m &= m - 1U;
                uint32_t boff = chunk << 5;
                uchar32 ri = *(const uchar32 *)(ri_buf + off), ro = *(const uchar32 *)(ro_buf + off);
                uchar32 gi = *(const uchar32 *)(gi_buf + off), go = *(const uchar32 *)(go_buf + off);
                uchar32 bi = *(const uchar32 *)(bi_buf + off), bo = *(const uchar32 *)(bo_buf + off);

                short16 dR0 = (short16)vcast(ro.lo) - (short16)vcast(ri.lo);
                short16 dG0 = (short16)vcast(go.lo) - (short16)vcast(gi.lo);
                short16 dB0 = (short16)vcast(bo.lo) - (short16)vcast(bi.lo);
                short16 dR1 = (short16)vcast(ro.hi) - (short16)vcast(ri.hi);
                short16 dG1 = (short16)vcast(go.hi) - (short16)vcast(gi.hi);
                short16 dB1 = (short16)vcast(bo.hi) - (short16)vcast(bi.hi);

                short16 dcb0 = xm6_srshr1_s16(dB0) - xm6_sqrdmulh_s(dR0, (short)(43 << 7)) - xm6_sqrdmulh_s(dG0, (short)(85 << 7));
                short16 dcr0 = xm6_srshr1_s16(dR0) - xm6_sqrdmulh_s(dG0, (short)(107 << 7)) - xm6_sqrdmulh_s(dB0, (short)(21 << 7));
                short16 dcb1 = xm6_srshr1_s16(dB1) - xm6_sqrdmulh_s(dR1, (short)(43 << 7)) - xm6_sqrdmulh_s(dG1, (short)(85 << 7));
                short16 dcr1 = xm6_srshr1_s16(dR1) - xm6_sqrdmulh_s(dG1, (short)(107 << 7)) - xm6_sqrdmulh_s(dB1, (short)(21 << 7));

                short16 cb0_u = *(const short16 *)(cb_buf + off),       cr0_u = *(const short16 *)(cr_buf + off);
                short16 cb1_u = *(const short16 *)(cb_buf + off + 16U), cr1_u = *(const short16 *)(cr_buf + off + 16U);

                uint8_t *cdst0 = exact_uv_out ? (exact_uv_out + (size_t)i * 64U)       : (c0 + boff);
                uint8_t *cdst1 = exact_uv_out ? (exact_uv_out + (size_t)i * 64U + 32U) : (c1 + boff);
                *(uchar32 *)cdst0 = xm6_clip_interleave_u8((short16)(cb0_u + dcb0), (short16)(cr0_u + dcr0));
                *(uchar32 *)cdst1 = xm6_clip_interleave_u8((short16)(cb1_u + dcb1), (short16)(cr1_u + dcr1));
                ++i;
                off += 32U;
            }
        }
    }
}

/* 3-micro-pass vectorized 256-px Live Stage 3 chroma delta apply */
static XM6_NOINLINE void live_s3_chroma_fast_256(const uint8_t * XM6_RESTRICT r_in,
                                                 const uint8_t * XM6_RESTRICT g_in,
                                                 const uint8_t * XM6_RESTRICT b_in,
                                                 const uint16_t * XM6_RESTRICT gr,
                                                 const uint16_t * XM6_RESTRICT gg,
                                                 const uint16_t * XM6_RESTRICT gb,
                                                 uint16_t * XM6_RESTRICT u_tmp,
                                                 uint8_t * XM6_RESTRICT r_out,
                                                 uint8_t * XM6_RESTRICT g_out,
                                                 uint8_t * XM6_RESTRICT b_out,
                                                 uint8_t * XM6_RESTRICT c0,
                                                 uint8_t * XM6_RESTRICT c1,
                                                 uint32_t lvl_idx)
{
    xm6_comp_planar_u15(r_in, gr, u_tmp, r_out, HDF_LIVE_GW, lvl_idx);
    xm6_comp_planar_u15(g_in, gg, u_tmp, g_out, HDF_LIVE_GW, lvl_idx);
    xm6_comp_planar_u15(b_in, gb, u_tmp, b_out, HDF_LIVE_GW, lvl_idx);

    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 dup_lo = *(const uchar32 *)cp->dup_lo16;
    const uchar32 dup_hi = *(const uchar32 *)cp->dup_hi16;

    {
        for (uint32_t gx = 0U; gx < HDF_LIVE_GW; gx += 16U) {
            short16 dR = (short16)vcast(*(const uchar16 *)(r_out + gx)) - (short16)vcast(*(const uchar16 *)(r_in + gx));
            short16 dG = (short16)vcast(*(const uchar16 *)(g_out + gx)) - (short16)vcast(*(const uchar16 *)(g_in + gx));
            short16 dB = (short16)vcast(*(const uchar16 *)(b_out + gx)) - (short16)vcast(*(const uchar16 *)(b_in + gx));

            short16 dcb = xm6_srshr1_s16(dB)
                        - xm6_sqrdmulh_s(dR, (short)(43 << 7))
                        - xm6_sqrdmulh_s(dG, (short)(85 << 7));
            short16 dcr = xm6_srshr1_s16(dR)
                        - xm6_sqrdmulh_s(dG, (short)(107 << 7))
                        - xm6_sqrdmulh_s(dB, (short)(21 << 7));

            short16 dcb0 = vperm(dcb, dcb, dup_lo);
            short16 dcb1 = vperm(dcb, dcb, dup_hi);
            short16 dcr0 = vperm(dcr, dcr, dup_lo);
            short16 dcr1 = vperm(dcr, dcr, dup_hi);

            uint32_t boff = gx << 2;
            uchar32 c0a = *(const uchar32 *)(c0 + boff);
            uchar32 c0b = *(const uchar32 *)(c0 + boff + 32U);
            uchar32 c1a = *(const uchar32 *)(c1 + boff);
            uchar32 c1b = *(const uchar32 *)(c1 + boff + 32U);
            *(uchar32 *)(c0 + boff)       = xm6_clip_interleave_u8((short16)vdeinterleave(c0a) + dcb0, (short16)vdeinterleave(odd, c0a) + dcr0);
            *(uchar32 *)(c0 + boff + 32U) = xm6_clip_interleave_u8((short16)vdeinterleave(c0b) + dcb1, (short16)vdeinterleave(odd, c0b) + dcr1);
            *(uchar32 *)(c1 + boff)       = xm6_clip_interleave_u8((short16)vdeinterleave(c1a) + dcb0, (short16)vdeinterleave(odd, c1a) + dcr0);
            *(uchar32 *)(c1 + boff + 32U) = xm6_clip_interleave_u8((short16)vdeinterleave(c1b) + dcb1, (short16)vdeinterleave(odd, c1b) + dcr1);
        }
    }
}

static inline void live_s3_hlerp_emit64(ushort16 prev, ushort16 cur, ushort16 next,
                                        uint16_t * XM6_RESTRICT dst64,
                                        uchar32 sh_m1, uchar32 sh_p1,
                                        uchar32 ilo, uchar32 ihi,
                                        uchar32 dup_lo, uchar32 dup_hi)
{
    ushort16 lft  = (ushort16)vperm(prev, cur,  sh_m1);
    ushort16 rgt  = (ushort16)vperm(cur,  next, sh_p1);
    ushort16 o_ev = xm6_urhadd_u16_q15(cur, xm6_uhadd_u16_q15(cur, lft));
    ushort16 o_od = xm6_urhadd_u16_q15(cur, xm6_uhadd_u16_q15(cur, rgt));
    ushort16 p0   = (ushort16)vperm(o_ev, o_od, ilo);
    ushort16 p1   = (ushort16)vperm(o_ev, o_od, ihi);
    *(ushort16 *)(dst64 +  0U) = (ushort16)vperm(p0, p0, dup_lo);
    *(ushort16 *)(dst64 + 16U) = (ushort16)vperm(p0, p0, dup_hi);
    *(ushort16 *)(dst64 + 32U) = (ushort16)vperm(p1, p1, dup_lo);
    *(ushort16 *)(dst64 + 48U) = (ushort16)vperm(p1, p1, dup_hi);
}

/* 2-pass aligned Bank0->Bank2->Bank1 vlerp + 1-load/iter vperm hlerp 256 -> 1024 (0 unaligned loads!) */
static XM6_NOINLINE void live_s3_comp_y_rowpair(const uint16_t * XM6_RESTRICT gy_r0,
                                                const uint16_t * XM6_RESTRICT gy_r1,
                                                uint16_t * XM6_RESTRICT tmp,
                                                uint16_t * XM6_RESTRICT vrow_y_1024,
                                                uint16_t * XM6_RESTRICT u_tmp,
                                                uint8_t * XM6_RESTRICT yr0,
                                                uint8_t * XM6_RESTRICT yr1,
                                                uint32_t fy_q8, uint32_t lvl_idx)
{
    short16 fy15 = (short16)(int16_t)(fy_q8 << 7);
    for (uint32_t x = 0U; x < HDF_LIVE_GW; x += 16U) {
        *(ushort16 *)(tmp + x) = xm6_lerp_q15(*(const ushort16 *)(gy_r0 + x),
                                              *(const ushort16 *)(gy_r1 + x), fy15);
    }

    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 sh_m1  = *(const uchar32 *)cp->sh_m1;
    const uchar32 sh_p1  = *(const uchar32 *)cp->sh_p1;
    const uchar32 ilo    = *(const uchar32 *)cp->interleave_lo;
    const uchar32 ihi    = *(const uchar32 *)cp->interleave_hi;
    const uchar32 dup_lo = *(const uchar32 *)cp->dup_lo16;
    const uchar32 dup_hi = *(const uchar32 *)cp->dup_hi16;

    ushort16 cur  = *(const ushort16 *)(tmp);
    ushort16 prev = (ushort16)cur[0];
    for (uint32_t k = 0U; k < HDF_LIVE_GW - 16U; k += 16U) {
        ushort16 next = *(const ushort16 *)(tmp + k + 16U);
        live_s3_hlerp_emit64(prev, cur, next, vrow_y_1024 + 4U * k,
                             sh_m1, sh_p1, ilo, ihi, dup_lo, dup_hi);
        prev = cur;
        cur  = next;
    }
    live_s3_hlerp_emit64(prev, cur, (ushort16)cur[15], vrow_y_1024 + 4U * (HDF_LIVE_GW - 16U),
                         sh_m1, sh_p1, ilo, ihi, dup_lo, dup_hi);

    /* Process yr0 & yr1 via proven 0.41 c/px xm6_comp_planar_u15 (Bank 0 || Bank 1 -> Bank 2 -> Bank 0!) */
    xm6_comp_planar_u15(yr0,        vrow_y_1024,        u_tmp, yr0,        512U, lvl_idx);
    xm6_comp_planar_u15(yr0 + 512U, vrow_y_1024 + 512U, u_tmp, yr0 + 512U, 512U, lvl_idx);
    xm6_comp_planar_u15(yr1,        vrow_y_1024,        u_tmp, yr1,        512U, lvl_idx);
    xm6_comp_planar_u15(yr1 + 512U, vrow_y_1024 + 512U, u_tmp, yr1 + 512U, 512U, lvl_idx);
}

static XM6_NOINLINE void live_s2_build_gy_block(const uint16_t * XM6_RESTRICT r_blk,
                                                const uint16_t * XM6_RESTRICT g_blk,
                                                const uint16_t * XM6_RESTRICT b_blk,
                                                uint16_t * XM6_RESTRICT y_blk,
                                                uint32_t count)
{
    for (uint32_t x = 0U; x < count; x += 16U) {
        short16 r = *(const short16 *)(r_blk + x);
        short16 g = *(const short16 *)(g_blk + x);
        short16 b = *(const short16 *)(b_blk + x);
        *(short16 *)(y_blk + x) = vaddsats16(
            vaddsats16(xm6_sqrdmulh_s(r, (short)(77 << 7)),
                       xm6_sqrdmulh_s(g, (short)(150 << 7))),
            xm6_sqrdmulh_s(b, (short)(29 << 7)));
    }
}

/* ============================================================================
 * Engine A2: LIVE_EVF_256_YC (1280x{850,852,854,856} NV12) — 256-bit XM6 SIMD
 * 0 B .rodata growth: permute tables initialized once in zero-wait IDM.
 * 100% bit-exact (0-diff) against ARM64 z8_hdf_live_nv12_1280.
 * ============================================================================ */

static XM6_MINSIZE void live_evf_init_perm_tbls(EvfPermTbls *p)
{
    memset(p, 0, sizeof(*p));
    XM6_NO_VEC_UNROLL
    for (uint32_t k = 0U; k < 8U; ++k) {
        uint32_t q = 5U * k;
        p->r52_a[2U * k]      = (uint8_t)(q + 0U);
        p->r52_a[2U * k + 1U] = (uint8_t)(q + 4U);
        p->r52_b[2U * k]      = (uint8_t)(q + 1U);
        p->r52_b[2U * k + 1U] = (uint8_t)(q + 3U);
        p->r52_c[2U * k]      = (uint8_t)(q + 2U);
        p->r52_c[2U * k + 1U] = (uint8_t)(q + 2U);
    }
    XM6_NO_VEC_UNROLL
    for (uint32_t i = 0U; i < 8U; ++i) {
        uint32_t qa = (i < 5U) ? i : 4U;
        uint32_t qb = 5U + qa;
        p->q4_0[i]      = (uint8_t)(4U * qa + 0U);
        p->q4_1[i]      = (uint8_t)(4U * qa + 1U);
        p->q4_2[i]      = (uint8_t)(4U * qa + 2U);
        p->q4_3[i]      = (uint8_t)(4U * qa + 3U);
        p->q4_0[8U + i] = (uint8_t)(4U * qb + 0U);
        p->q4_1[8U + i] = (uint8_t)(4U * qb + 1U);
        p->q4_2[8U + i] = (uint8_t)(4U * qb + 2U);
        p->q4_3[8U + i] = (uint8_t)(4U * qb + 3U);
    }
    XM6_NO_VEC_UNROLL
    for (uint32_t j = 0U; j < 20U; ++j) {
        uint32_t k = xm6_udiv32(j, 5U);
        uint32_t r = j - 5U * k;
        uint8_t idx = (r < 2U) ? (uint8_t)(2U * k)
                    : ((r == 2U) ? (uint8_t)(16U + k) : (uint8_t)(2U * k + 1U));
        if (j < 16U) p->exp20_lo[j] = idx;
        else         p->exp20_tail[j - 16U] = idx;
    }
    XM6_NO_VEC_UNROLL
    for (uint32_t pidx = 0U; pidx < 40U; ++pidx) {
        uint32_t k = xm6_udiv32(pidx, 5U);
        uint32_t r = pidx - 5U * k;
        uint32_t seg = pidx >> 4;
        uint32_t j   = pidx & 15U;
        uint8_t m_v = 0U, f_v = (uint8_t)j;
        if (r == 0U)      m_v = (uint8_t)(2U * k);
        else if (r == 1U) m_v = (uint8_t)(2U * k + 1U);
        else if (r == 2U) m_v = (uint8_t)(16U + 2U * k);
        else if (r == 3U) m_v = (uint8_t)(16U + 2U * k + 1U);
        else              f_v = (uint8_t)(16U + k);
        if (seg == 0U)      { p->hl_m0[j] = m_v; p->hl_f0[j] = f_v; }
        else if (seg == 1U) { p->hl_m1[j] = m_v; p->hl_f1[j] = f_v; }
        else                { p->hl_m2[j] = m_v; p->hl_f2[j] = f_v; }
    }
    XM6_NO_VEC_UNROLL
    for (uint32_t i = 0U; i < 16U; ++i) {
        p->rot8[i] = (uint8_t)((i + 8U) & 15U);
    }
}

static inline uchar32 live_evf_reduce_5to2_u8_16(uchar32 v_lo, uchar32 v_hi,
                                                 uchar32 r52_a, uchar32 r52_b, uchar32 r52_c)
{
    uchar32 a = (uchar32)vperm(v_lo, v_hi, r52_a);
    uchar32 b = (uchar32)vperm(v_lo, v_hi, r52_b);
    uchar32 c = (uchar32)vperm(v_lo, v_hi, r52_c);
    return xm6_urhadd_u8(b, xm6_urhadd_u8(a, xm6_uhadd_u8(a, c)));
}

static inline ushort16 live_evf_reduce_5to2_u16_8(ushort16 e0, ushort16 e1,
                                                  uchar32 r52_a, uchar32 r52_b, uchar32 r52_c)
{
    ushort16 a = (ushort16)vperm(e0, e1, r52_a);
    ushort16 b = (ushort16)vperm(e0, e1, r52_b);
    ushort16 c = (ushort16)vperm(e0, e1, r52_c);
    return xm6_urhadd_u16_q15(b, xm6_urhadd_u16_q15(a, xm6_uhadd_u16_q15(a, c)));
}

static XM6_NOINLINE void live_evf_s1_unpack_640(const uint8_t y_rows[6][HDF_EVF_W],
                                                const uint8_t c_rows[3][HDF_EVF_W],
                                                uint32_t n_crows, uint32_t mono,
                                                uint8_t evf_y640[3][HDF_EVF_CW_STRIDE],
                                                uint8_t evf_cb640[3][HDF_EVF_CW_STRIDE],
                                                uint8_t evf_cr640[3][HDF_EVF_CW_STRIDE])
{
    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 even_idx = *(const uchar32 *)cp->even16;
    const uchar32 odd_idx  = *(const uchar32 *)cp->odd16;
    for (uint32_t r = 0U; r < n_crows; ++r) {
        const uint8_t * XM6_RESTRICT yr0 = y_rows[2U * r];
        const uint8_t * XM6_RESTRICT yr1 = y_rows[2U * r + 1U];
        uint8_t * XM6_RESTRICT ydst      = evf_y640[r];
        if (mono) {
            for (uint32_t x = 0U; x < HDF_EVF_CW; x += 32U) {
                uint32_t boff = x << 1;
                uchar32 y0a = *(const uchar32 *)(yr0 + boff);
                uchar32 y0b = *(const uchar32 *)(yr0 + boff + 32U);
                uchar32 y1a = *(const uchar32 *)(yr1 + boff);
                uchar32 y1b = *(const uchar32 *)(yr1 + boff + 32U);
                *(uchar32 *)(ydst + x) = xm6_uhadd_u8(
                    xm6_urhadd_u8((uchar32)vperm(y0a, y0b, even_idx), (uchar32)vperm(y0a, y0b, odd_idx)),
                    xm6_urhadd_u8((uchar32)vperm(y1a, y1b, even_idx), (uchar32)vperm(y1a, y1b, odd_idx)));
            }
        } else {
            const uint8_t * XM6_RESTRICT cr  = c_rows[r];
            uint8_t * XM6_RESTRICT cbdst     = evf_cb640[r];
            uint8_t * XM6_RESTRICT crdst     = evf_cr640[r];
            for (uint32_t x = 0U; x < HDF_EVF_CW; x += 32U) {
                uint32_t boff = x << 1;
                uchar32 y0a = *(const uchar32 *)(yr0 + boff);
                uchar32 y0b = *(const uchar32 *)(yr0 + boff + 32U);
                uchar32 y1a = *(const uchar32 *)(yr1 + boff);
                uchar32 y1b = *(const uchar32 *)(yr1 + boff + 32U);
                uchar32 ca  = *(const uchar32 *)(cr  + boff);
                uchar32 cb  = *(const uchar32 *)(cr  + boff + 32U);
                *(uchar32 *)(ydst + x) = xm6_uhadd_u8(
                    xm6_urhadd_u8((uchar32)vperm(y0a, y0b, even_idx), (uchar32)vperm(y0a, y0b, odd_idx)),
                    xm6_urhadd_u8((uchar32)vperm(y1a, y1b, even_idx), (uchar32)vperm(y1a, y1b, odd_idx)));
                *(uchar32 *)(cbdst + x) = (uchar32)vperm(ca, cb, even_idx);
                *(uchar32 *)(crdst + x) = (uchar32)vperm(ca, cb, odd_idx);
            }
        }
    }
}

static XM6_MINSIZE void live_evf_s1_mono_hi_256(Xm6LiveV2IdmWs *idm, uint32_t n_crows,
                                                 uint32_t hi_mask, uint16_t * XM6_RESTRICT gr_out)
{
    const Xm6ConstPool *cp   = xm6_cp_ptr();
    const ushort16 lin_base  = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp   = *(const uchar32  *)cp->lin_slp;
    const EvfPermTbls *ep    = &idm->s1_evf.perm;
    const uchar32  r52_a     = *(const uchar32 *)ep->r52_a;
    const uchar32  r52_b     = *(const uchar32 *)ep->r52_b;
    const uchar32  r52_c     = *(const uchar32 *)ep->r52_c;
    const short16  b0        = *(const short16 *)(idm->s1_evf.boost_u16 +  0U);
    const short16  b1        = *(const short16 *)(idm->s1_evf.boost_u16 + 16U);
    const short16  b2        = *(const short16 *)(idm->s1_evf.boost_u16 + 32U);
    const short16  b3        = *(const short16 *)(idm->s1_evf.boost_u16 + 48U);
    const ushort16 v32767    = (ushort16)32767U;
    uint16_t * XM6_RESTRICT se = idm->s1_evf.slow_e[0];

    while (hi_mask != 0U) {
        uint32_t chunk = ctz32_portable(hi_mask);
        hi_mask &= hi_mask - 1U;
        uint32_t cx0  = chunk * 20U;
        uint32_t goff = chunk << 3;
        ushort16 eg0 = (ushort16)0U, eg1 = (ushort16)0U, eg2 = (ushort16)0U;
        XM6_NO_UNROLL
        for (uint32_t r = 0U; r < n_crows; ++r) {
            const uint8_t *yp = idm->s1_evf.evf_y640[r] + cx0;
            ushort16 lr0 = xm6_knot16_lin_16px(*(const uchar32 *)yp, lin_base, lin_slp);
            short16  bh0 = xm6_boost64_lookup_16((ushort16)vshiftr(lr0, (unsigned char)9U), b0, b1, b2, b3);
            *(ushort16 *)(se + 0U) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lr0 + (ushort16)2U), (unsigned char)2U) +
                                                     (ushort16)xm6_sqrdmulh_v(bh0, (short16)lr0)), v32767);

            ushort16 lr1 = xm6_knot16_lin_16px(*(const uchar32 *)(yp + 4U), lin_base, lin_slp);
            short16  bh1 = xm6_boost64_lookup_16((ushort16)vshiftr(lr1, (unsigned char)9U), b0, b1, b2, b3);
            *(ushort16 *)(se + 4U) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lr1 + (ushort16)2U), (unsigned char)2U) +
                                                     (ushort16)xm6_sqrdmulh_v(bh1, (short16)lr1)), v32767);

            ushort16 egr = live_evf_reduce_5to2_u16_8(*(const ushort16 *)(se + 0U),
                                                      *(const ushort16 *)(se + 16U),
                                                      r52_a, r52_b, r52_c);
            if (r == 0U) eg0 = egr;
            else if (r == 1U) eg1 = egr;
            else eg2 = egr;
        }
        ushort16 g_fin = (n_crows == 2U)
                             ? xm6_urhadd_u16_q15(eg0, eg1)
                             : xm6_urhadd_u16_q15(eg1, xm6_uhadd_u16_q15(eg0, eg2));
        *(ushort8 *)(gr_out + goff) = g_fin.lo;
    }
}

static XM6_MINSIZE void live_evf_s1_mono_256(Xm6LiveV2IdmWs *idm, uint32_t n_crows,
                                              uint32_t skip_srgb_thr,
                                              uint16_t * XM6_RESTRICT gr_out)
{
    const Xm6ConstPool *cp   = xm6_cp_ptr();
    const ushort16 lin_base  = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp   = *(const uchar32  *)cp->lin_slp;
    const EvfPermTbls *ep    = &idm->s1_evf.perm;
    const uchar32  r52_a     = *(const uchar32 *)ep->r52_a;
    const uchar32  r52_b     = *(const uchar32 *)ep->r52_b;
    const uchar32  r52_c     = *(const uchar32 *)ep->r52_c;
    const uchar32  q4_0      = *(const uchar32 *)ep->q4_0;
    const uchar32  q4_1      = *(const uchar32 *)ep->q4_1;
    const uchar32  q4_2      = *(const uchar32 *)ep->q4_2;
    const uchar32  q4_3      = *(const uchar32 *)ep->q4_3;
    uint32_t hi_mask = 0U;

    XM6_NO_UNROLL
    for (uint32_t pair = 0U; pair < 16U; ++pair) {
        uint32_t cx0 = pair * 40U;
        uint32_t gx0 = pair << 4;
        uchar32 y0a = *(const uchar32 *)(idm->s1_evf.evf_y640[0] + cx0);
        uchar32 y0b = *(const uchar32 *)(idm->s1_evf.evf_y640[0] + cx0 + 32U);
        uchar32 y1a = *(const uchar32 *)(idm->s1_evf.evf_y640[1] + cx0);
        uchar32 y1b = *(const uchar32 *)(idm->s1_evf.evf_y640[1] + cx0 + 32U);
        uchar32 ym_lo = vmax(y0a, y1a), ym_hi = vmax(y0b, y1b);
        uchar32 yv_lo, yv_hi;
        if (n_crows == 2U) {
            yv_lo = xm6_urhadd_u8(y0a, y1a);
            yv_hi = xm6_urhadd_u8(y0b, y1b);
        } else {
            uchar32 y2a = *(const uchar32 *)(idm->s1_evf.evf_y640[2] + cx0);
            uchar32 y2b = *(const uchar32 *)(idm->s1_evf.evf_y640[2] + cx0 + 32U);
            ym_lo = vmax(ym_lo, y2a);
            ym_hi = vmax(ym_hi, y2b);
            yv_lo = xm6_urhadd_u8(y1a, xm6_uhadd_u8(y0a, y2a));
            yv_hi = xm6_urhadd_u8(y1b, xm6_uhadd_u8(y0b, y2b));
        }
        uchar32 yq_max = vmax(vmax((uchar32)vperm(ym_lo, ym_hi, q4_0), (uchar32)vperm(ym_lo, ym_hi, q4_1)),
                              vmax((uchar32)vperm(ym_lo, ym_hi, q4_2), (uchar32)vperm(ym_lo, ym_hi, q4_3)));
        uint32_t hi16   = vcmp(gt, yq_max, (unsigned char)skip_srgb_thr);
        uint32_t bit_lo = 1U << (pair << 1);
        if (hi16 & 0x00FFU) hi_mask |= bit_lo;
        if (hi16 & 0xFF00U) hi_mask |= (bit_lo << 1);

        uchar32  y16 = live_evf_reduce_5to2_u8_16(yv_lo, yv_hi, r52_a, r52_b, r52_c);
        ushort16 lr  = xm6_knot16_lin_16px(y16, lin_base, lin_slp);
        *(ushort16 *)(gr_out + gx0) = (ushort16)vshiftr((ushort16)(lr + (ushort16)2U), (unsigned char)2U);
    }
    if (__builtin_expect(hi_mask != 0U, 0)) {
        live_evf_s1_mono_hi_256(idm, n_crows, hi_mask, gr_out);
    }
}

static XM6_NOINLINE void live_evf_s1_rowgroup_slow_256(Xm6LiveV2IdmWs *idm, uint32_t n_crows,
                                                       short c_neu, short c_src,
                                                       uint16_t * XM6_RESTRICT gr_out,
                                                       uint16_t * XM6_RESTRICT gg_out,
                                                       uint16_t * XM6_RESTRICT gb_out,
                                                       uint8_t * XM6_RESTRICT r256_out,
                                                       uint8_t * XM6_RESTRICT g256_out,
                                                       uint8_t * XM6_RESTRICT b256_out,
                                                       uint32_t slow_mask)
{
    const Xm6ConstPool *cp   = xm6_cp_ptr();
    const ushort16 lin_base  = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp   = *(const uchar32  *)cp->lin_slp;
    const EvfPermTbls *ep    = &idm->s1_evf.perm;
    const uchar32  r52_a     = *(const uchar32 *)ep->r52_a;
    const uchar32  r52_b     = *(const uchar32 *)ep->r52_b;
    const uchar32  r52_c     = *(const uchar32 *)ep->r52_c;
    uint8_t  * XM6_RESTRICT sr = idm->s1_evf.slow_rgb[0];
    uint8_t  * XM6_RESTRICT sg = idm->s1_evf.slow_rgb[1];
    uint8_t  * XM6_RESTRICT sb = idm->s1_evf.slow_rgb[2];
    uint16_t * XM6_RESTRICT ser = idm->s1_evf.slow_e[0];
    uint16_t * XM6_RESTRICT seg = idm->s1_evf.slow_e[1];
    uint16_t * XM6_RESTRICT seb = idm->s1_evf.slow_e[2];

    while (slow_mask != 0U) {
        uint32_t chunk = ctz32_portable(slow_mask);
        slow_mask &= slow_mask - 1U;
        uint32_t cx0  = chunk * 20U;
        uint32_t goff = chunk << 3;

        uchar32  rr0 = (uchar32)0U, rr1 = (uchar32)0U, rr2 = (uchar32)0U;
        uchar32  gg0 = (uchar32)0U, gg1 = (uchar32)0U, gg2 = (uchar32)0U;
        uchar32  bb0 = (uchar32)0U, bb1 = (uchar32)0U, bb2 = (uchar32)0U;
        ushort16 er_g0 = (ushort16)0U, er_g1 = (ushort16)0U, er_g2 = (ushort16)0U;
        ushort16 eg_g0 = (ushort16)0U, eg_g1 = (ushort16)0U, eg_g2 = (ushort16)0U;
        ushort16 eb_g0 = (ushort16)0U, eb_g1 = (ushort16)0U, eb_g2 = (ushort16)0U;

        XM6_NO_UNROLL
        for (uint32_t r = 0U; r < n_crows; ++r) {
            const uint8_t *yp  = idm->s1_evf.evf_y640[r]  + cx0;
            const uint8_t *cbp = idm->s1_evf.evf_cb640[r] + cx0;
            const uint8_t *crp = idm->s1_evf.evf_cr640[r] + cx0;

            ushort16 er0, eg0, eb0, er1, eg1, eb1;
            uchar32 rv0 = (uchar32)0U, gv0 = (uchar32)0U, bv0 = (uchar32)0U;
            uchar32 rv1 = (uchar32)0U, gv1 = (uchar32)0U, bv1 = (uchar32)0U;
            xm6_live_s1_energy_16(*(const uchar32 *)yp, *(const uchar32 *)cbp, *(const uchar32 *)crp,
                                  idm->s1_evf.boost_u16, lin_base, lin_slp, c_neu, c_src,
                                  er0, eg0, eb0, rv0, gv0, bv0);
            *(uchar16  *)(sr  + 0U) = rv0.lo;
            *(uchar16  *)(sg  + 0U) = gv0.lo;
            *(uchar16  *)(sb  + 0U) = bv0.lo;
            *(ushort16 *)(ser + 0U) = er0;
            *(ushort16 *)(seg + 0U) = eg0;
            *(ushort16 *)(seb + 0U) = eb0;

            xm6_live_s1_energy_16(*(const uchar32 *)(yp + 4U), *(const uchar32 *)(cbp + 4U), *(const uchar32 *)(crp + 4U),
                                  idm->s1_evf.boost_u16, lin_base, lin_slp, c_neu, c_src,
                                  er1, eg1, eb1, rv1, gv1, bv1);
            *(uchar16  *)(sr  + 4U) = rv1.lo;
            *(uchar16  *)(sg  + 4U) = gv1.lo;
            *(uchar16  *)(sb  + 4U) = bv1.lo;
            *(ushort16 *)(ser + 4U) = er1;
            *(ushort16 *)(seg + 4U) = eg1;
            *(ushort16 *)(seb + 4U) = eb1;

            uchar32 sr_v = *(const uchar32 *)sr;
            uchar32 sg_v = *(const uchar32 *)sg;
            uchar32 sb_v = *(const uchar32 *)sb;
            uchar32 r8 = live_evf_reduce_5to2_u8_16(sr_v, sr_v, r52_a, r52_b, r52_c);
            uchar32 g8 = live_evf_reduce_5to2_u8_16(sg_v, sg_v, r52_a, r52_b, r52_c);
            uchar32 b8 = live_evf_reduce_5to2_u8_16(sb_v, sb_v, r52_a, r52_b, r52_c);
            ushort16 gr8 = live_evf_reduce_5to2_u16_8(*(const ushort16 *)ser, *(const ushort16 *)(ser + 16U), r52_a, r52_b, r52_c);
            ushort16 gg8 = live_evf_reduce_5to2_u16_8(*(const ushort16 *)seg, *(const ushort16 *)(seg + 16U), r52_a, r52_b, r52_c);
            ushort16 gb8 = live_evf_reduce_5to2_u16_8(*(const ushort16 *)seb, *(const ushort16 *)(seb + 16U), r52_a, r52_b, r52_c);

            if (r == 0U) {
                rr0 = r8; gg0 = g8; bb0 = b8; er_g0 = gr8; eg_g0 = gg8; eb_g0 = gb8;
            } else if (r == 1U) {
                rr1 = r8; gg1 = g8; bb1 = b8; er_g1 = gr8; eg_g1 = gg8; eb_g1 = gb8;
            } else {
                rr2 = r8; gg2 = g8; bb2 = b8; er_g2 = gr8; eg_g2 = gg8; eb_g2 = gb8;
            }
        }

        uchar32  rf, gf, bf;
        ushort16 grf, ggf, gbf;
        if (n_crows == 2U) {
            rf  = xm6_urhadd_u8(rr0, rr1);
            gf  = xm6_urhadd_u8(gg0, gg1);
            bf  = xm6_urhadd_u8(bb0, bb1);
            grf = xm6_urhadd_u16_q15(er_g0, er_g1);
            ggf = xm6_urhadd_u16_q15(eg_g0, eg_g1);
            gbf = xm6_urhadd_u16_q15(eb_g0, eb_g1);
        } else {
            rf  = xm6_urhadd_u8(rr1, xm6_uhadd_u8(rr0, rr2));
            gf  = xm6_urhadd_u8(gg1, xm6_uhadd_u8(gg0, gg2));
            bf  = xm6_urhadd_u8(bb1, xm6_uhadd_u8(bb0, bb2));
            grf = xm6_urhadd_u16_q15(er_g1, xm6_uhadd_u16_q15(er_g0, er_g2));
            ggf = xm6_urhadd_u16_q15(eg_g1, xm6_uhadd_u16_q15(eg_g0, eg_g2));
            gbf = xm6_urhadd_u16_q15(eb_g1, xm6_uhadd_u16_q15(eb_g0, eb_g2));
        }

        *(ushort8 *)(gr_out + goff) = grf.lo;
        *(ushort8 *)(gg_out + goff) = ggf.lo;
        *(ushort8 *)(gb_out + goff) = gbf.lo;
        *(uint64_t *)(r256_out + goff) = *(const uint64_t *)&rf;
        *(uint64_t *)(g256_out + goff) = *(const uint64_t *)&gf;
        *(uint64_t *)(b256_out + goff) = *(const uint64_t *)&bf;
    }
}

static XM6_NOINLINE void live_evf_s1_rowgroup_256(Xm6LiveV2IdmWs *idm, uint32_t bank, uint32_t n_crows,
                                                  uint16_t * XM6_RESTRICT gr_out,
                                                  uint16_t * XM6_RESTRICT gg_out,
                                                  uint16_t * XM6_RESTRICT gb_out,
                                                  uint8_t * XM6_RESTRICT r256_out,
                                                  uint8_t * XM6_RESTRICT g256_out,
                                                  uint8_t * XM6_RESTRICT b256_out,
                                                  uint32_t * XM6_RESTRICT c_edge_mask_out,
                                                  uint32_t * XM6_RESTRICT y_edge_mask_out,
                                                  uint32_t monochrome,
                                                  uint32_t neu_q8, uint32_t skip_srgb_thr)
{
    live_evf_s1_unpack_640(idm->s1_evf.y_rows[bank], idm->s1_evf.c_rows[bank], n_crows, monochrome,
                           idm->s1_evf.evf_y640, idm->s1_evf.evf_cb640, idm->s1_evf.evf_cr640);
    if (__builtin_expect(monochrome != 0U, 0)) {
        *c_edge_mask_out = 0U;
        *y_edge_mask_out = 0U;
        live_evf_s1_mono_256(idm, n_crows, skip_srgb_thr, gr_out);
        return;
    }
    const short c_neu = hdf_live_q15_from_q8(neu_q8);
    const short c_src = hdf_live_q15_from_q8((neu_q8 < 256U) ? (256U - neu_q8) : 0U);

    const Xm6ConstPool *cp   = xm6_cp_ptr();
    const ushort16 lin_base  = *(const ushort16 *)cp->lin_base;
    const uchar32  lin_slp   = *(const uchar32  *)cp->lin_slp;
    const uchar32  red4      = *(const uchar32  *)cp->red4;
    const uchar32  red2      = *(const uchar32  *)cp->red2;
    const uchar32  red1      = *(const uchar32  *)cp->red1;
    const EvfPermTbls *ep    = &idm->s1_evf.perm;
    const uchar32  r52_a     = *(const uchar32 *)ep->r52_a;
    const uchar32  r52_b     = *(const uchar32 *)ep->r52_b;
    const uchar32  r52_c     = *(const uchar32 *)ep->r52_c;
    const uchar32  q4_0      = *(const uchar32 *)ep->q4_0;
    const uchar32  q4_1      = *(const uchar32 *)ep->q4_1;
    const uchar32  q4_2      = *(const uchar32 *)ep->q4_2;
    const uchar32  q4_3      = *(const uchar32 *)ep->q4_3;
    const short16  b0        = *(const short16 *)(idm->s1_evf.boost_u16 +  0U);
    const short16  b1        = *(const short16 *)(idm->s1_evf.boost_u16 + 16U);
    const short16  b2        = *(const short16 *)(idm->s1_evf.boost_u16 + 32U);
    const short16  b3        = *(const short16 *)(idm->s1_evf.boost_u16 + 48U);
    uint32_t c_mask = 0U, y_mask = 0U, slow_mask = 0U;

    for (uint32_t pair = 0U; pair < 16U; ++pair) {
        uint32_t cx0 = pair * 40U;
        uint32_t gx0 = pair << 4;

        uchar32 y0a  = *(const uchar32 *)(idm->s1_evf.evf_y640[0]  + cx0);
        uchar32 y0b  = *(const uchar32 *)(idm->s1_evf.evf_y640[0]  + cx0 + 32U);
        uchar32 y1a  = *(const uchar32 *)(idm->s1_evf.evf_y640[1]  + cx0);
        uchar32 y1b  = *(const uchar32 *)(idm->s1_evf.evf_y640[1]  + cx0 + 32U);
        uchar32 cb0a = *(const uchar32 *)(idm->s1_evf.evf_cb640[0] + cx0);
        uchar32 cb0b = *(const uchar32 *)(idm->s1_evf.evf_cb640[0] + cx0 + 32U);
        uchar32 cb1a = *(const uchar32 *)(idm->s1_evf.evf_cb640[1] + cx0);
        uchar32 cb1b = *(const uchar32 *)(idm->s1_evf.evf_cb640[1] + cx0 + 32U);
        uchar32 cr0a = *(const uchar32 *)(idm->s1_evf.evf_cr640[0] + cx0);
        uchar32 cr0b = *(const uchar32 *)(idm->s1_evf.evf_cr640[0] + cx0 + 32U);
        uchar32 cr1a = *(const uchar32 *)(idm->s1_evf.evf_cr640[1] + cx0);
        uchar32 cr1b = *(const uchar32 *)(idm->s1_evf.evf_cr640[1] + cx0 + 32U);

        uchar32 ym0  = vmax(y0a,  y1a),  ym1  = vmax(y0b,  y1b);
        uchar32 yn0  = vmin(y0a,  y1a),  yn1  = vmin(y0b,  y1b);
        uchar32 cbm0 = vmax(cb0a, cb1a), cbm1 = vmax(cb0b, cb1b);
        uchar32 cbn0 = vmin(cb0a, cb1a), cbn1 = vmin(cb0b, cb1b);
        uchar32 crm0 = vmax(cr0a, cr1a), crm1 = vmax(cr0b, cr1b);
        uchar32 crn0 = vmin(cr0a, cr1a), crn1 = vmin(cr0b, cr1b);
        uchar32 yva, yvb, cbva, cbvb, crva, crvb;

        if (n_crows == 2U) {
            yva  = xm6_urhadd_u8(y0a,  y1a);  yvb  = xm6_urhadd_u8(y0b,  y1b);
            cbva = xm6_urhadd_u8(cb0a, cb1a); cbvb = xm6_urhadd_u8(cb0b, cb1b);
            crva = xm6_urhadd_u8(cr0a, cr1a); crvb = xm6_urhadd_u8(cr0b, cr1b);
        } else {
            uchar32 y2a  = *(const uchar32 *)(idm->s1_evf.evf_y640[2]  + cx0);
            uchar32 y2b  = *(const uchar32 *)(idm->s1_evf.evf_y640[2]  + cx0 + 32U);
            uchar32 cb2a = *(const uchar32 *)(idm->s1_evf.evf_cb640[2] + cx0);
            uchar32 cb2b = *(const uchar32 *)(idm->s1_evf.evf_cb640[2] + cx0 + 32U);
            uchar32 cr2a = *(const uchar32 *)(idm->s1_evf.evf_cr640[2] + cx0);
            uchar32 cr2b = *(const uchar32 *)(idm->s1_evf.evf_cr640[2] + cx0 + 32U);
            ym0  = vmax(ym0,  y2a);  ym1  = vmax(ym1,  y2b);
            yn0  = vmin(yn0,  y2a);  yn1  = vmin(yn1,  y2b);
            cbm0 = vmax(cbm0, cb2a); cbm1 = vmax(cbm1, cb2b);
            cbn0 = vmin(cbn0, cb2a); cbn1 = vmin(cbn1, cb2b);
            crm0 = vmax(crm0, cr2a); crm1 = vmax(crm1, cr2b);
            crn0 = vmin(crn0, cr2a); crn1 = vmin(crn1, cr2b);
            yva  = xm6_urhadd_u8(y1a,  xm6_uhadd_u8(y0a,  y2a));
            yvb  = xm6_urhadd_u8(y1b,  xm6_uhadd_u8(y0b,  y2b));
            cbva = xm6_urhadd_u8(cb1a, xm6_uhadd_u8(cb0a, cb2a));
            cbvb = xm6_urhadd_u8(cb1b, xm6_uhadd_u8(cb0b, cb2b));
            crva = xm6_urhadd_u8(cr1a, xm6_uhadd_u8(cr0a, cr2a));
            crvb = xm6_urhadd_u8(cr1b, xm6_uhadd_u8(cr0b, cr2b));
        }

        uchar32 yq_max  = vmax(vmax((uchar32)vperm(ym0,  ym1,  q4_0), (uchar32)vperm(ym0,  ym1,  q4_1)),
                               vmax((uchar32)vperm(ym0,  ym1,  q4_2), (uchar32)vperm(ym0,  ym1,  q4_3)));
        uchar32 yq_min  = vmin(vmin((uchar32)vperm(yn0,  yn1,  q4_0), (uchar32)vperm(yn0,  yn1,  q4_1)),
                               vmin((uchar32)vperm(yn0,  yn1,  q4_2), (uchar32)vperm(yn0,  yn1,  q4_3)));
        uchar32 cbq_max = vmax(vmax((uchar32)vperm(cbm0, cbm1, q4_0), (uchar32)vperm(cbm0, cbm1, q4_1)),
                               vmax((uchar32)vperm(cbm0, cbm1, q4_2), (uchar32)vperm(cbm0, cbm1, q4_3)));
        uchar32 cbq_min = vmin(vmin((uchar32)vperm(cbn0, cbn1, q4_0), (uchar32)vperm(cbn0, cbn1, q4_1)),
                               vmin((uchar32)vperm(cbn0, cbn1, q4_2), (uchar32)vperm(cbn0, cbn1, q4_3)));
        uchar32 crq_max = vmax(vmax((uchar32)vperm(crm0, crm1, q4_0), (uchar32)vperm(crm0, crm1, q4_1)),
                               vmax((uchar32)vperm(crm0, crm1, q4_2), (uchar32)vperm(crm0, crm1, q4_3)));
        uchar32 crq_min = vmin(vmin((uchar32)vperm(crn0, crn1, q4_0), (uchar32)vperm(crn0, crn1, q4_1)),
                               vmin((uchar32)vperm(crn0, crn1, q4_2), (uchar32)vperm(crn0, crn1, q4_3)));

        uchar32 y_span_v = yq_max - yq_min;
        uchar32 c_span_v = vmax((uchar32)(cbq_max - cbq_min), (uchar32)(crq_max - crq_min));
        uchar32 sat_v    = vmax(vmax(vabssub(cbq_max, (unsigned char)128U), vabssub(cbq_min, (unsigned char)128U)),
                                vmax(vabssub(crq_max, (unsigned char)128U), vabssub(crq_min, (unsigned char)128U)));

        uint32_t y_gt48   = vcmp(gt, y_span_v, (unsigned char)48U);
        uint32_t c_gt16   = vcmp(gt, c_span_v, (unsigned char)16U);
        uint32_t sat_gt16 = vcmp(gt, sat_v,    (unsigned char)16U);
        uint32_t y_gt40   = vcmp(gt, y_span_v, (unsigned char)40U);

        uint32_t c_lo   = pair << 1;
        uint32_t bit_lo = 1U << c_lo;
        uint32_t bit_hi = bit_lo << 1;
        uint32_t y48_lo = ((y_gt48 & 0x00FFU) != 0U) ? 1U : 0U;
        uint32_t y48_hi = ((y_gt48 & 0xFF00U) != 0U) ? 1U : 0U;
        uint32_t c16_lo = ((c_gt16 & 0x00FFU) != 0U) ? 1U : 0U;
        uint32_t c16_hi = ((c_gt16 & 0xFF00U) != 0U) ? 1U : 0U;
        uint32_t s16_lo = ((sat_gt16 & 0x00FFU) != 0U) ? 1U : 0U;
        uint32_t s16_hi = ((sat_gt16 & 0xFF00U) != 0U) ? 1U : 0U;

        y_mask |= y48_lo ? bit_lo : 0U;
        y_mask |= y48_hi ? bit_hi : 0U;
        c_mask |= (c16_lo | (y48_lo & s16_lo)) ? bit_lo : 0U;
        c_mask |= (c16_hi | (y48_hi & s16_hi)) ? bit_hi : 0U;

        uchar32 ym_r4 = vmax(yq_max, (uchar32)vperm(yq_max, yq_max, red4));
        uchar32 sm_r4 = vmax(sat_v,  (uchar32)vperm(sat_v,  sat_v,  red4));
        uchar32 ym_r2 = vmax(ym_r4,  (uchar32)vperm(ym_r4,  ym_r4,  red2));
        uchar32 sm_r2 = vmax(sm_r4,  (uchar32)vperm(sm_r4,  sm_r4,  red2));
        uchar32 ym_r1 = vmax(ym_r2,  (uchar32)vperm(ym_r2,  ym_r2,  red1));
        uchar32 sm_r1 = vmax(sm_r2,  (uchar32)vperm(sm_r2,  sm_r2,  red1));
        uint32_t edge_16 = (y_gt40 | c_gt16);
        uint32_t e_lo = ((edge_16 & 0x00FFU) != 0U) & (((uint32_t)ym_r1[0] + 2U * (uint32_t)sm_r1[0]) > skip_srgb_thr);
        uint32_t e_hi = ((edge_16 & 0xFF00U) != 0U) & (((uint32_t)ym_r1[8] + 2U * (uint32_t)sm_r1[8]) > skip_srgb_thr);
        slow_mask |= e_lo ? bit_lo : 0U;
        slow_mask |= e_hi ? bit_hi : 0U;

        /* Fast-path 16 cells (two 8-cell chunks) at full 256-bit vector width */
        uchar32 y256  = live_evf_reduce_5to2_u8_16(yva,  yvb,  r52_a, r52_b, r52_c);
        uchar32 cb256 = live_evf_reduce_5to2_u8_16(cbva, cbvb, r52_a, r52_b, r52_c);
        uchar32 cr256 = live_evf_reduce_5to2_u8_16(crva, crvb, r52_a, r52_b, r52_c);

        short16 y256_s = (short16)vcast(y256.lo);
        short16 cb     = (short16)vcast(cb256.lo) - (short16)128;
        short16 crv    = (short16)vcast(cr256.lo) - (short16)128;
        short16 dr  = crv + xm6_sqrdmulh_s(crv, (short)(103 << 7));
        short16 db  = cb  + xm6_sqrdmulh_s(cb,  (short)(198 << 7));
        short16 dg  = -(xm6_sqrdmulh_s(cb, (short)(88 << 7)) + xm6_sqrdmulh_s(crv, (short)(183 << 7)));
        short16 vr  = vclip((short16)(y256_s + dr), (short)0, (short)255);
        short16 vg  = vclip((short16)(y256_s + dg), (short)0, (short)255);
        short16 vb  = vclip((short16)(y256_s + db), (short)0, (short)255);

        uchar32 r32 = (uchar32)0U, g32 = (uchar32)0U, b32 = (uchar32)0U;
        r32.lo = vcast(satu, vr);
        g32.lo = vcast(satu, vg);
        b32.lo = vcast(satu, vb);
        *(uchar16 *)(r256_out + gx0) = r32.lo;
        *(uchar16 *)(g256_out + gx0) = g32.lo;
        *(uchar16 *)(b256_out + gx0) = b32.lo;

        ushort16 lr = xm6_knot16_lin_16px(r32, lin_base, lin_slp);
        ushort16 lg = xm6_knot16_lin_16px(g32, lin_base, lin_slp);
        ushort16 lb = xm6_knot16_lin_16px(b32, lin_base, lin_slp);

        ushort16 lmax = vmax(vmax(lr, lg), lb);
        short16 llum_s = vaddsats16(
            vaddsats16(xm6_sqrdmulh_s((short16)lr, (short)(77 << 7)),
                       xm6_sqrdmulh_s((short16)lg, (short)(150 << 7))),
            xm6_sqrdmulh_s((short16)lb, (short)(29 << 7)));
        ushort16 ldrv = vmax((ushort16)llum_s, (ushort16)(lmax - (ushort16)vshiftr(lmax, (unsigned char)3U)));
        short16 bh = xm6_boost64_lookup_16((ushort16)vshiftr(ldrv, (unsigned char)9U), b0, b1, b2, b3);
        short16 nt = xm6_sqrdmulh_s((short16)ldrv, c_neu);
        short16 mr = vaddsats16(xm6_sqrdmulh_s((short16)lr, c_src), nt);
        short16 mg = vaddsats16(xm6_sqrdmulh_s((short16)lg, c_src), nt);
        short16 mb = vaddsats16(xm6_sqrdmulh_s((short16)lb, c_src), nt);
        const ushort16 v32767 = (ushort16)32767U;
        *(ushort16 *)(gr_out + gx0) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lr + (ushort16)2U), (unsigned char)2U) + (ushort16)xm6_sqrdmulh_v(bh, mr)), v32767);
        *(ushort16 *)(gg_out + gx0) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lg + (ushort16)2U), (unsigned char)2U) + (ushort16)xm6_sqrdmulh_v(bh, mg)), v32767);
        *(ushort16 *)(gb_out + gx0) = vmin((ushort16)((ushort16)vshiftr((ushort16)(lb + (ushort16)2U), (unsigned char)2U) + (ushort16)xm6_sqrdmulh_v(bh, mb)), v32767);
    }

    if (__builtin_expect(slow_mask != 0U, 0)) {
        live_evf_s1_rowgroup_slow_256(idm, n_crows, c_neu, c_src, gr_out, gg_out, gb_out,
                                      r256_out, g256_out, b256_out, slow_mask);
    }
    *c_edge_mask_out = c_mask;
    *y_edge_mask_out = y_mask;
}

static XM6_NOINLINE void live_evf_s3_chroma_fast_256(Xm6LiveV2IdmWs *idm, uint32_t bank, uint32_t slot,
                                                     uint32_t n_crows, uint32_t skip_mask, uint32_t lvl_idx)
{
    const uint8_t  * XM6_RESTRICT r_in = idm->s3_evf.r_in_tile[slot];
    const uint8_t  * XM6_RESTRICT g_in = idm->s3_evf.g_in_tile[slot];
    const uint8_t  * XM6_RESTRICT b_in = idm->s3_evf.b_in_tile[slot];
    const uint16_t * XM6_RESTRICT gr   = idm->s3_evf.gr_tile[slot];
    const uint16_t * XM6_RESTRICT gg   = idm->s3_evf.gg_tile[slot];
    const uint16_t * XM6_RESTRICT gb   = idm->s3_evf.gb_tile[slot];
    uint8_t  * XM6_RESTRICT r_out = idm->s3_evf.r_out;
    uint8_t  * XM6_RESTRICT g_out = idm->s3_evf.g_out;
    uint8_t  * XM6_RESTRICT b_out = idm->s3_evf.b_out;
    int16_t  * XM6_RESTRICT dcb_a = idm->s3_evf.dcb;
    int16_t  * XM6_RESTRICT dcr_a = idm->s3_evf.dcr;

    xm6_comp_planar_u15(r_in, gr, idm->s3_evf.u_tmp, r_out, HDF_LIVE_GW, lvl_idx);
    xm6_comp_planar_u15(g_in, gg, idm->s3_evf.u_tmp, g_out, HDF_LIVE_GW, lvl_idx);
    xm6_comp_planar_u15(b_in, gb, idm->s3_evf.u_tmp, b_out, HDF_LIVE_GW, lvl_idx);

    for (uint32_t gx = 0U; gx < HDF_LIVE_GW; gx += 16U) {
        short16 dR = (short16)vcast(*(const uchar16 *)(r_out + gx)) - (short16)vcast(*(const uchar16 *)(r_in + gx));
        short16 dG = (short16)vcast(*(const uchar16 *)(g_out + gx)) - (short16)vcast(*(const uchar16 *)(g_in + gx));
        short16 dB = (short16)vcast(*(const uchar16 *)(b_out + gx)) - (short16)vcast(*(const uchar16 *)(b_in + gx));
        *(short16 *)(dcb_a + gx) = xm6_srshr1_s16(dB)
                                 - xm6_sqrdmulh_s(dR, (short)(43 << 7))
                                 - xm6_sqrdmulh_s(dG, (short)(85 << 7));
        *(short16 *)(dcr_a + gx) = xm6_srshr1_s16(dR)
                                 - xm6_sqrdmulh_s(dG, (short)(107 << 7))
                                 - xm6_sqrdmulh_s(dB, (short)(21 << 7));
    }

    const Xm6ConstPool *cp   = xm6_cp_ptr();
    const uchar32 even_idx   = *(const uchar32 *)cp->even16;
    const uchar32 odd_idx    = *(const uchar32 *)cp->odd16;
    const EvfPermTbls *ep    = &idm->s3_evf.perm;
    const uchar32 exp20_lo   = *(const uchar32 *)ep->exp20_lo;
    const uchar32 exp20_tail = *(const uchar32 *)ep->exp20_tail;

    XM6_NO_UNROLL
    for (uint32_t chunk = 0U; chunk < 32U; ++chunk) {
        if (skip_mask & (1U << chunk)) continue;
        uint32_t goff = chunk << 3;
        uint32_t boff = chunk * 40U;

        /* Note: dcb_a[256] is followed by dcr_a[256] (so reading short16 at chunk=31 offset 248 is 100% in-bounds!) */
        short16 dcb_v = *(const short16 *)(dcb_a + goff);
        short16 dcr_v = *(const short16 *)(dcr_a + goff);
        short16 cb_mid = vaddmpy(rnd, (short16)vperm(dcb_v, dcb_v, even_idx),
                                      (short16)vperm(dcb_v, dcb_v, odd_idx), (short)1, (unsigned char)1U);
        short16 cr_mid = vaddmpy(rnd, (short16)vperm(dcr_v, dcr_v, even_idx),
                                      (short16)vperm(dcr_v, dcr_v, odd_idx), (short)1, (unsigned char)1U);

        short16 dcb0 = vperm(dcb_v, cb_mid, exp20_lo);
        short16 dcr0 = vperm(dcr_v, cr_mid, exp20_lo);
        short16 dcb1 = vperm(dcb_v, cb_mid, exp20_tail);
        short16 dcr1 = vperm(dcr_v, cr_mid, exp20_tail);

        XM6_NO_UNROLL
        for (uint32_t r = 0U; r < n_crows; ++r) {
            uint8_t *cp_r = idm->s3_evf.c_rows[bank][r] + boff;
            uchar32 c0_v  = *(const uchar32 *)cp_r;
            *(uchar32 *)cp_r = xm6_clip_interleave_u8((short16)vdeinterleave(c0_v) + dcb0,
                                                      (short16)vdeinterleave(odd, c0_v) + dcr0);
            uchar32 c1_v  = *(const uchar32 *)(cp_r + 32U);
            uchar32 o1_v  = xm6_clip_interleave_u8((short16)vdeinterleave(c1_v) + dcb1,
                                                   (short16)vdeinterleave(odd, c1_v) + dcr1);
            *(uint64_t *)(cp_r + 32U) = *(const uint64_t *)&o1_v;
        }
    }
}

static XM6_NOINLINE void live_evf_s3_chroma_exact_masked(Xm6LiveV2IdmWs *idm, uint32_t bank, uint32_t slot,
                                                         uint32_t n_crows, uint32_t mask, uint32_t lvl_idx)
{
    uint8_t chunks[32];
    uint32_t cnt = 0U;
    uint32_t m = mask;
    XM6_NO_VEC_UNROLL
    while (m != 0U) {
        chunks[cnt++] = (uint8_t)ctz32_portable(m);
        m &= m - 1U;
    }
    if (cnt == 0U) return;

    const uint16_t * XM6_RESTRICT gr = idm->s3_evf.gr_tile[slot];
    const uint16_t * XM6_RESTRICT gg = idm->s3_evf.gg_tile[slot];
    const uint16_t * XM6_RESTRICT gb = idm->s3_evf.gb_tile[slot];
    uint8_t  * XM6_RESTRICT ri_buf = idm->s3_evf.ex_rgb_in[0];
    uint8_t  * XM6_RESTRICT gi_buf = idm->s3_evf.ex_rgb_in[1];
    uint8_t  * XM6_RESTRICT bi_buf = idm->s3_evf.ex_rgb_in[2];
    uint8_t  * XM6_RESTRICT ro_buf = idm->s3_evf.ex_rgb_out[0];
    uint8_t  * XM6_RESTRICT go_buf = idm->s3_evf.ex_rgb_out[1];
    uint8_t  * XM6_RESTRICT bo_buf = idm->s3_evf.ex_rgb_out[2];
    uint16_t * XM6_RESTRICT sr_buf = idm->s3_evf.ex_s[0];
    uint16_t * XM6_RESTRICT sg_buf = idm->s3_evf.ex_s[1];
    uint16_t * XM6_RESTRICT sb_buf = idm->s3_evf.ex_s[2];
    int16_t  * XM6_RESTRICT cb_buf = idm->s3_evf.ex_cb_u;
    int16_t  * XM6_RESTRICT cr_buf = idm->s3_evf.ex_cr_u;

    for (uint32_t base_i = 0U; base_i < cnt; base_i += 16U) {
        uint32_t bcnt = cnt - base_i;
        if (bcnt > 16U) bcnt = 16U;
        uint32_t n_px = bcnt * n_crows * 20U;

        /* Pass A: Gather 20-col chunks -> packed RGB_in + S_r/g/b + Cb/Cr */
        {
            const Xm6ConstPool *cp   = xm6_cp_ptr();
            const uchar32 even_idx   = *(const uchar32 *)cp->even16;
            const uchar32 odd_idx    = *(const uchar32 *)cp->odd16;
            const EvfPermTbls *ep    = &idm->s3_evf.perm;
            const uchar32 exp20_lo   = *(const uchar32 *)ep->exp20_lo;
            const uchar32 exp20_tail = *(const uchar32 *)ep->exp20_tail;

            for (uint32_t i = 0U; i < bcnt; ++i) {
                uint32_t chunk = chunks[base_i + i];
                uint32_t goff  = chunk << 3;
                uint32_t boff  = chunk * 40U;

                ushort16 gr_v = *(const ushort16 *)(gr + goff);
                ushort16 gg_v = *(const ushort16 *)(gg + goff);
                ushort16 gb_v = *(const ushort16 *)(gb + goff);
                ushort16 gr_m = xm6_urhadd_u16_q15((ushort16)vperm(gr_v, gr_v, even_idx), (ushort16)vperm(gr_v, gr_v, odd_idx));
                ushort16 gg_m = xm6_urhadd_u16_q15((ushort16)vperm(gg_v, gg_v, even_idx), (ushort16)vperm(gg_v, gg_v, odd_idx));
                ushort16 gb_m = xm6_urhadd_u16_q15((ushort16)vperm(gb_v, gb_v, even_idx), (ushort16)vperm(gb_v, gb_v, odd_idx));
                ushort16 sr0 = (ushort16)vperm(gr_v, gr_m, exp20_lo), sr1 = (ushort16)vperm(gr_v, gr_m, exp20_tail);
                ushort16 sg0 = (ushort16)vperm(gg_v, gg_m, exp20_lo), sg1 = (ushort16)vperm(gg_v, gg_m, exp20_tail);
                ushort16 sb0 = (ushort16)vperm(gb_v, gb_m, exp20_lo), sb1 = (ushort16)vperm(gb_v, gb_m, exp20_tail);

                for (uint32_t r = 0U; r < n_crows; ++r) {
                    uint32_t poff = (i * n_crows + r) * 20U;
                    *(ushort16 *)(sr_buf + poff)       = sr0;
                    *(uint64_t *)(sr_buf + poff + 16U) = *(const uint64_t *)&sr1;
                    *(ushort16 *)(sg_buf + poff)       = sg0;
                    *(uint64_t *)(sg_buf + poff + 16U) = *(const uint64_t *)&sg1;
                    *(ushort16 *)(sb_buf + poff)       = sb0;
                    *(uint64_t *)(sb_buf + poff + 16U) = *(const uint64_t *)&sb1;

                    const uint8_t *yr0 = idm->s3_evf.y_rows[bank][2U * r] + boff;
                    const uint8_t *yr1 = idm->s3_evf.y_rows[bank][2U * r + 1U] + boff;
                    const uint8_t *cr  = idm->s3_evf.c_rows[bank][r] + boff;

                    XM6_NO_UNROLL
                    for (uint32_t h = 0U; h < 2U; ++h) {
                        uint32_t b_sh = h << 3; /* 0, then 8 bytes */
                        uint32_t p_sh = h << 2; /* 0, then 4 px */
                        uchar32 y0_32 = *(const uchar32 *)(yr0 + b_sh);
                        uchar32 y1_32 = *(const uchar32 *)(yr1 + b_sh);
                        uchar32 c_32  = *(const uchar32 *)(cr  + b_sh);
                        uchar32 yh_32 = xm6_uhadd_u8(
                            xm6_urhadd_u8((uchar32)vperm(y0_32, y0_32, even_idx), (uchar32)vperm(y0_32, y0_32, odd_idx)),
                            xm6_urhadd_u8((uchar32)vperm(y1_32, y1_32, even_idx), (uchar32)vperm(y1_32, y1_32, odd_idx)));
                        short16 cb_u = (short16)vdeinterleave(c_32);
                        short16 cr_u = (short16)vdeinterleave(odd, c_32);
                        *(short16 *)(cb_buf + poff + p_sh) = cb_u;
                        *(short16 *)(cr_buf + poff + p_sh) = cr_u;

                        short16 cb  = cb_u - (short16)128;
                        short16 crv = cr_u - (short16)128;
                        short16 yh  = (short16)vcast(yh_32.lo);
                        short16 dr  = crv + xm6_sqrdmulh_s(crv, (short)(103 << 7));
                        short16 db  = cb  + xm6_sqrdmulh_s(cb,  (short)(198 << 7));
                        short16 dg  = -(xm6_sqrdmulh_s(cb, (short)(88 << 7)) + xm6_sqrdmulh_s(crv, (short)(183 << 7)));
                        *(uchar16 *)(ri_buf + poff + p_sh) = vcast(satu, vclip((short16)(yh + dr), (short)0, (short)255));
                        *(uchar16 *)(gi_buf + poff + p_sh) = vcast(satu, vclip((short16)(yh + dg), (short)0, (short)255));
                        *(uchar16 *)(bi_buf + poff + p_sh) = vcast(satu, vclip((short16)(yh + db), (short)0, (short)255));
                    }
                }
            }
        }

        /* Pass B: Shared 3-VPU-saturated planar composite */
        xm6_comp_planar_u15(ri_buf, sr_buf, idm->s3_evf.u_tmp, ro_buf, n_px, lvl_idx);
        xm6_comp_planar_u15(gi_buf, sg_buf, idm->s3_evf.u_tmp, go_buf, n_px, lvl_idx);
        xm6_comp_planar_u15(bi_buf, sb_buf, idm->s3_evf.u_tmp, bo_buf, n_px, lvl_idx);

        /* Pass C: RGB delta -> in-place CbCr scatter (overlapping 0..15 & 4..19 using saved cb_buf/cr_buf!) */
        for (uint32_t i = 0U; i < bcnt; ++i) {
            uint32_t boff = (uint32_t)chunks[base_i + i] * 40U;
            for (uint32_t r = 0U; r < n_crows; ++r) {
                uint32_t poff = (i * n_crows + r) * 20U;
                uint8_t *cdst = idm->s3_evf.c_rows[bank][r] + boff;
                XM6_NO_UNROLL
                for (uint32_t h = 0U; h < 2U; ++h) {
                    uint32_t p_sh = h << 2;
                    uint32_t b_sh = h << 3;
                    short16 dR = (short16)vcast(*(const uchar16 *)(ro_buf + poff + p_sh)) - (short16)vcast(*(const uchar16 *)(ri_buf + poff + p_sh));
                    short16 dG = (short16)vcast(*(const uchar16 *)(go_buf + poff + p_sh)) - (short16)vcast(*(const uchar16 *)(gi_buf + poff + p_sh));
                    short16 dB = (short16)vcast(*(const uchar16 *)(bo_buf + poff + p_sh)) - (short16)vcast(*(const uchar16 *)(bi_buf + poff + p_sh));
                    short16 dcb = xm6_srshr1_s16(dB) - xm6_sqrdmulh_s(dR, (short)(43 << 7)) - xm6_sqrdmulh_s(dG, (short)(85 << 7));
                    short16 dcr = xm6_srshr1_s16(dR) - xm6_sqrdmulh_s(dG, (short)(107 << 7)) - xm6_sqrdmulh_s(dB, (short)(21 << 7));
                    short16 cb_u = *(const short16 *)(cb_buf + poff + p_sh);
                    short16 cr_u = *(const short16 *)(cr_buf + poff + p_sh);
                    *(uchar32 *)(cdst + b_sh) = xm6_clip_interleave_u8((short16)(cb_u + dcb), (short16)(cr_u + dcr));
                }
            }
        }
    }
}

static inline void live_evf_hlerp_emit80_dup(ushort16 ab, ushort16 cd, ushort16 o4_8,
                                             uint16_t * XM6_RESTRICT dst80,
                                             uchar32 hl_m0, uchar32 hl_m1, uchar32 hl_m2,
                                             uchar32 hl_f0, uchar32 hl_f1, uchar32 hl_f2,
                                             uchar32 dup_lo, uchar32 dup_hi)
{
    ushort16 w0 = (ushort16)vperm((ushort16)vperm(ab, cd, hl_m0), o4_8, hl_f0);
    ushort16 w1 = (ushort16)vperm((ushort16)vperm(ab, cd, hl_m1), o4_8, hl_f1);
    ushort16 w2 = (ushort16)vperm((ushort16)vperm(ab, cd, hl_m2), o4_8, hl_f2);
    *(ushort16 *)(dst80 +  0U) = (ushort16)vperm(w0, w0, dup_lo);
    *(ushort16 *)(dst80 + 16U) = (ushort16)vperm(w0, w0, dup_hi);
    *(ushort16 *)(dst80 + 32U) = (ushort16)vperm(w1, w1, dup_lo);
    *(ushort16 *)(dst80 + 48U) = (ushort16)vperm(w1, w1, dup_hi);
    *(ushort16 *)(dst80 + 64U) = (ushort16)vperm(w2, w2, dup_lo);
}

static XM6_NOINLINE void live_evf_s3_comp_y_rowpair(const uint16_t * XM6_RESTRICT gy_r0,
                                                    const uint16_t * XM6_RESTRICT gy_r1,
                                                    Xm6LiveV2IdmWs *idm,
                                                    uint8_t * XM6_RESTRICT yr0,
                                                    uint8_t * XM6_RESTRICT yr1,
                                                    uint32_t fy_q8, uint32_t lvl_idx)
{
    uint16_t * XM6_RESTRICT vr          = idm->s3_evf.vrow_y_256 + 16U;
    uint16_t * XM6_RESTRICT vrow_y_1280 = idm->s3_evf.vrow_y_1280;
    uint16_t * XM6_RESTRICT u_tmp       = idm->s3_evf.u_tmp;

    short16 fy15 = (short16)(int16_t)(fy_q8 << 7);
    for (uint32_t x = 0U; x < HDF_LIVE_GW; x += 16U) {
        *(ushort16 *)(vr + x) = xm6_lerp_q15(*(const ushort16 *)(gy_r0 + x),
                                             *(const ushort16 *)(gy_r1 + x), fy15);
    }
    vr[-1]  = vr[0];
    vr[256] = vr[255];

    {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        const uchar32 even_idx = *(const uchar32 *)cp->even16;
        const uchar32 odd_idx  = *(const uchar32 *)cp->odd16;
        const uchar32 sh_m1    = *(const uchar32 *)cp->sh_m1;
        const uchar32 sh_p1    = *(const uchar32 *)cp->sh_p1;
        const uchar32 ilo      = *(const uchar32 *)cp->interleave_lo;
        const uchar32 ihi      = *(const uchar32 *)cp->interleave_hi;
        const uchar32 dup_lo   = *(const uchar32 *)cp->dup_lo16;
        const uchar32 dup_hi   = *(const uchar32 *)cp->dup_hi16;
        const EvfPermTbls *ep  = &idm->s3_evf.perm;
        const uchar32 hl_m0    = *(const uchar32 *)ep->hl_m0;
        const uchar32 hl_m1    = *(const uchar32 *)ep->hl_m1;
        const uchar32 hl_m2    = *(const uchar32 *)ep->hl_m2;
        const uchar32 hl_f0    = *(const uchar32 *)ep->hl_f0;
        const uchar32 hl_f1    = *(const uchar32 *)ep->hl_f1;
        const uchar32 hl_f2    = *(const uchar32 *)ep->hl_f2;
        const uchar32 rot8     = *(const uchar32 *)ep->rot8;

        ushort16 cur_v0 = *(const ushort16 *)(vr + 0U);
        ushort16 cur_v1 = *(const ushort16 *)(vr + 16U);
        ushort16 cur_ev = (ushort16)vperm(cur_v0, cur_v1, even_idx);
        ushort16 cur_od = (ushort16)vperm(cur_v0, cur_v1, odd_idx);
        ushort16 prev_od = (ushort16)vr[-1];

        XM6_NO_UNROLL
        for (uint32_t iter = 0U; iter < 8U; ++iter) {
            ushort16 nxt_ev, nxt_od;
            if (iter < 7U) {
                uint32_t off = (iter + 1U) * 32U;
                ushort16 nv0 = *(const ushort16 *)(vr + off);
                ushort16 nv1 = *(const ushort16 *)(vr + off + 16U);
                nxt_ev = (ushort16)vperm(nv0, nv1, even_idx);
                nxt_od = (ushort16)vperm(nv0, nv1, odd_idx);
            } else {
                nxt_ev = (ushort16)vr[256];
                nxt_od = cur_od;
            }

            ushort16 vm1 = (ushort16)vperm(prev_od, cur_od, sh_m1);
            ushort16 vp2 = (ushort16)vperm(cur_ev,  nxt_ev, sh_p1);

            ushort16 o0 = xm6_lerp_q15(vm1,    cur_ev, (short16)(int16_t)(179 << 7));
            ushort16 o1 = xm6_lerp_q15(cur_ev, cur_od, (short16)(int16_t)( 26 << 7));
            ushort16 o2 = xm6_urhadd_u16_q15(cur_ev, cur_od);
            ushort16 o3 = xm6_lerp_q15(cur_ev, cur_od, (short16)(int16_t)(230 << 7));
            ushort16 o4 = xm6_lerp_q15(cur_od, vp2,    (short16)(int16_t)( 77 << 7));

            ushort16 ab0 = (ushort16)vperm(o0, o1, ilo);
            ushort16 ab1 = (ushort16)vperm(o0, o1, ihi);
            ushort16 cd0 = (ushort16)vperm(o2, o3, ilo);
            ushort16 cd1 = (ushort16)vperm(o2, o3, ihi);
            ushort16 o4_hi = (ushort16)vperm(o4, o4, rot8);

            uint16_t *dst = vrow_y_1280 + iter * 160U;
            live_evf_hlerp_emit80_dup(ab0, cd0, o4,    dst,       hl_m0, hl_m1, hl_m2, hl_f0, hl_f1, hl_f2, dup_lo, dup_hi);
            live_evf_hlerp_emit80_dup(ab1, cd1, o4_hi, dst + 80U, hl_m0, hl_m1, hl_m2, hl_f0, hl_f1, hl_f2, dup_lo, dup_hi);

            prev_od = cur_od;
            cur_ev  = nxt_ev;
            cur_od  = nxt_od;
        }
    }

    xm6_comp_planar_u15(yr0,         vrow_y_1280,         u_tmp, yr0,         512U, lvl_idx);
    xm6_comp_planar_u15(yr0 + 512U,  vrow_y_1280 + 512U,  u_tmp, yr0 + 512U,  512U, lvl_idx);
    xm6_comp_planar_u15(yr0 + 1024U, vrow_y_1280 + 1024U, u_tmp, yr0 + 1024U, 256U, lvl_idx);
    xm6_comp_planar_u15(yr1,         vrow_y_1280,         u_tmp, yr1,         512U, lvl_idx);
    xm6_comp_planar_u15(yr1 + 512U,  vrow_y_1280 + 512U,  u_tmp, yr1 + 512U,  512U, lvl_idx);
    xm6_comp_planar_u15(yr1 + 1024U, vrow_y_1280 + 1024U, u_tmp, yr1 + 1024U, 256U, lvl_idx);
}

#endif /* __cevaxm6__ */

static XM6_MINSIZE void live_init_boost_u16(int16_t *boost_u16, const HdfPreset *pr, const HdfStylePreset *sp)
{
    XM6_NO_VEC_UNROLL
    for (uint32_t k = 0U; k < 64U; ++k) {
        uint32_t ldrv  = k * 1024U + 512U;
        if (ldrv > 65535U) ldrv = 65535U;
        uint32_t over  = (ldrv > sp->knee_q16) ? (ldrv - sp->knee_q16) : 0U;
        uint32_t t     = (over * (uint32_t)sp->quad_inv_span) >> 16;
        uint32_t quad  = (t * t) >> 10;
        uint32_t cover = (ldrv > HDF_CORE_KNEE_Q16) ? (ldrv - HDF_CORE_KNEE_Q16) : 0U;
        uint32_t tc    = (cover * 5U) >> 6;
        uint32_t core  = (tc * tc) >> 10;
        uint32_t raw   = quad * pr->boost_quad_q14 + core * pr->boost_core_q14;
        uint32_t boost = ((raw >> 10) * 256U + 128U) >> 8;
        if (boost > 49151U) boost = 49151U;
        boost_u16[k] = (int16_t)(boost >> 1);
    }
}

#if defined(__cevaxm6__)
static XM6_MINSIZE void live_run_stage2_common(Xm6LiveV2IdmWs *idm, Xm6LiveV2ExtWs *ext,
                                               uint32_t gh, uint32_t mono,
                                               const HdfPreset *pr, const HdfStylePreset *sp,
                                               uint32_t level, const HdfDmaCtx *dma)
{
    const uint32_t gw = HDF_LIVE_GW;
    live_build_channel_pyramid_idm(idm, ext->grid_r, gh, pr, sp, level, dma);
    if (!mono) {
        live_build_channel_pyramid_idm(idm, ext->grid_g, gh, pr, sp, level, dma);
        live_build_channel_pyramid_idm(idm, ext->grid_b, gh, pr, sp, level, dma);
        for (uint32_t y = 0U; y < gh; y += HDF_LIVE_GY_BATCH) {
            uint32_t bn    = (gh - y > HDF_LIVE_GY_BATCH) ? HDF_LIVE_GY_BATCH : (gh - y);
            size_t   goff  = (size_t)y * gw;
            uint32_t bytes = bn * gw * 2U;
            hdf_dma_1d_r(dma, idm->s2.gy.r_blk, (uint64_t)(uintptr_t)(ext->grid_r + goff), bytes);
            hdf_dma_1d_r(dma, idm->s2.gy.g_blk, (uint64_t)(uintptr_t)(ext->grid_g + goff), bytes);
            live_s2_build_gy_block(idm->s2.gy.r_blk, idm->s2.gy.g_blk, idm->s2.grid_ch + goff,
                                   idm->s2.gy.y_blk, bn * gw);
            hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_y + goff), idm->s2.gy.y_blk, bytes);
        }
    }
}

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
static XM6_MINSIZE void live_nikon_dma_gtile_nosync(int8_t *dst, uint64_t gtile_addr,
                                                    uint32_t row0, uint32_t nrows)
{
    uint32_t g_r0 = row0 & (Z8_XM6_HDF_GTILE_H - 1U);
    if (g_r0 + nrows <= Z8_XM6_HDF_GTILE_H) {
        nikon_dma_1d_r_nosync(dst, gtile_addr + (uint64_t)g_r0 * Z8_XM6_HDF_GTILE_W,
                              nrows * Z8_XM6_HDF_GTILE_W);
    } else {
        uint32_t first_n = Z8_XM6_HDF_GTILE_H - g_r0;
        nikon_dma_1d_r_nosync(dst, gtile_addr + (uint64_t)g_r0 * Z8_XM6_HDF_GTILE_W,
                              first_n * Z8_XM6_HDF_GTILE_W);
        nikon_dma_1d_r_nosync(dst + (size_t)first_n * Z8_XM6_HDF_GTILE_W, gtile_addr,
                              (nrows - first_n) * Z8_XM6_HDF_GTILE_W);
    }
}
#endif

static XM6_MINSIZE void live_dma_gtile_rows_sync(const HdfDmaCtx *dma, int8_t *dst,
                                                 uint64_t gtile_addr,
                                                 uint32_t row0, uint32_t nrows)
{
    uint32_t g_r0 = row0 & (Z8_XM6_HDF_GTILE_H - 1U);
    if (g_r0 + nrows <= Z8_XM6_HDF_GTILE_H) {
        hdf_dma_1d_r(dma, dst, gtile_addr + (uint64_t)g_r0 * Z8_XM6_HDF_GTILE_W,
                     nrows * Z8_XM6_HDF_GTILE_W);
    } else {
        uint32_t first_n = Z8_XM6_HDF_GTILE_H - g_r0;
        hdf_dma_1d_r(dma, dst, gtile_addr + (uint64_t)g_r0 * Z8_XM6_HDF_GTILE_W,
                     first_n * Z8_XM6_HDF_GTILE_W);
        hdf_dma_1d_r(dma, dst + (size_t)first_n * Z8_XM6_HDF_GTILE_W, gtile_addr,
                     (nrows - first_n) * Z8_XM6_HDF_GTILE_W);
    }
}

/* Bit-exact 256-bit SIMD Nikon Zf 512x256 tile grain (0-diff vs ARM z8_zf_grain_live_apply_tile) */
static XM6_NOINLINE void live_s3_apply_gtile_row(uint8_t * XM6_RESTRICT y_row,
                                                 const int8_t * XM6_RESTRICT trow,
                                                 uint32_t width,
                                                 uint32_t row_y)
{
    uint32_t tx  = ((row_y >> 8) * Z8_XM6_HDF_GTILE_TWIST) & (Z8_XM6_HDF_GTILE_W - 1U);
    uint32_t x   = 0U;
    uint32_t rem = width;
    while (rem > 0U) {
        uint32_t seg = Z8_XM6_HDF_GTILE_W - tx;
        if (seg > rem) seg = rem;
        uint8_t * XM6_RESTRICT py      = y_row + x;
        const int8_t * XM6_RESTRICT pg = trow + tx;
        uint32_t i = 0U;
#if defined(__cevaxm6__)
        const uchar32 v255 = (uchar32)255U;
        const uchar32 v32  = (uchar32)32U;
        for (; i + 32U <= seg; i += 32U) {
            uchar32 y32  = *(const uchar32 *)(py + i);
            char32  g32  = *(const char32  *)(pg + i);
            uchar32 m_y  = vmin(y32, (uchar32)(v255 - y32));
            uchar32 c_y  = vmin(m_y, v32);
            uchar32 t32  = c_y + c_y;
            char32  d32  = vmpyadd(g32, t32, (short)32, (unsigned char)6U);
            short16 r_lo = (short16)vcast(y32.lo) + (short16)vcast(d32.lo);
            short16 r_hi = (short16)vcast(y32.hi) + (short16)vcast(d32.hi);
            vst(satu, r_lo, py + i);
            vst(satu, r_hi, py + i + 16U);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; i < seg; ++i) {
            int32_t y  = (int32_t)py[i];
            int32_t g  = (int32_t)pg[i];
            int32_t lo = y << 1;
            int32_t hi = (255 - y) << 1;
            int32_t t  = (lo < hi) ? lo : hi;
            if (t > 64) t = 64;
            int32_t delta = ashr_s32(g * t + 32, 6U);
            py[i] = clamp_u8(y + delta);
        }
        x   += seg;
        rem -= seg;
        tx   = (tx + seg) & (Z8_XM6_HDF_GTILE_W - 1U);
    }
}

static XM6_MINSIZE void live_s3_apply_gtile_rows(uint8_t *y_base,
                                                 uint8_t *pre_y_base,
                                                 const int8_t *gtile_base,
                                                 uint32_t width,
                                                 uint32_t row0,
                                                 uint32_t nrows,
                                                 uint32_t save_pre)
{
    if (save_pre) {
#if defined(__cevaxm6__)
        xm6_vpu_memcpy(pre_y_base, y_base, nrows * width);
#else
        memcpy(pre_y_base, y_base, (size_t)nrows * width);
#endif
    }
    for (uint32_t k = 0U; k < nrows; ++k) {
        live_s3_apply_gtile_row(y_base + (size_t)k * width,
                                gtile_base + (size_t)k * Z8_XM6_HDF_GTILE_W,
                                width, row0 + k);
    }
}

typedef struct {
    uint64_t dy_base;
    uint64_t dc_base;
    uint64_t tee_y_base;
    uint64_t tee_c_base;
    uint32_t dy_st;
    uint32_t dc_st;
    uint32_t tee_y_st;
    uint32_t tee_c_st;
    uint32_t width;
    uint32_t mono;
    uint32_t copy_c_mono;
    uint32_t tee_lbuf;
} LiveS3WriteCfg;

static XM6_MINSIZE void live_s3_writeback_strip(const LiveS3WriteCfg *wcfg,
                                                const HdfDmaCtx *dma,
                                                uint32_t cy0,
                                                uint32_t c_rows_n,
                                                uint32_t y_rows_n,
                                                const uint8_t *y_src,
                                                const uint8_t *c_src,
                                                const uint8_t *tee_y_src,
                                                uint32_t *tx_tok,
                                                uint32_t *tx_pend)
{
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    if (dma->ops == NULL) {
        if (wcfg->tee_lbuf) {
            if (!wcfg->mono) {
                nikon_dma_2d_w_nosync(wcfg->tee_c_base + (uint64_t)cy0 * wcfg->tee_c_st, wcfg->tee_c_st,
                                      c_src, wcfg->width, wcfg->width, c_rows_n);
            }
            nikon_dma_2d_w_nosync(wcfg->tee_y_base + (uint64_t)(2U * cy0) * wcfg->tee_y_st, wcfg->tee_y_st,
                                  tee_y_src, wcfg->width, wcfg->width, y_rows_n);
        }
        if (!wcfg->mono || wcfg->copy_c_mono) {
            nikon_dma_2d_w_nosync(wcfg->dc_base + (uint64_t)cy0 * wcfg->dc_st, wcfg->dc_st,
                                  c_src, wcfg->width, wcfg->width, c_rows_n);
        }
        *tx_tok  = nikon_dma_2d_w_async(wcfg->dy_base + (uint64_t)(2U * cy0) * wcfg->dy_st, wcfg->dy_st,
                                        y_src, wcfg->width, wcfg->width, y_rows_n);
        *tx_pend = 1U;
        return;
    }
#endif
    (void)tx_tok;
    (void)tx_pend;
    if (wcfg->tee_lbuf) {
        if (!wcfg->mono) {
            hdf_dma_2d_w(dma, wcfg->tee_c_base + (uint64_t)cy0 * wcfg->tee_c_st, wcfg->tee_c_st,
                         c_src, wcfg->width, wcfg->width, c_rows_n);
        }
        hdf_dma_2d_w(dma, wcfg->tee_y_base + (uint64_t)(2U * cy0) * wcfg->tee_y_st, wcfg->tee_y_st,
                     tee_y_src, wcfg->width, wcfg->width, y_rows_n);
    }
    if (!wcfg->mono || wcfg->copy_c_mono) {
        hdf_dma_2d_w(dma, wcfg->dc_base + (uint64_t)cy0 * wcfg->dc_st, wcfg->dc_st,
                     c_src, wcfg->width, wcfg->width, c_rows_n);
    }
    hdf_dma_2d_w(dma, wcfg->dy_base + (uint64_t)(2U * cy0) * wcfg->dy_st, wcfg->dy_st,
                 y_src, wcfg->width, wcfg->width, y_rows_n);
}

static XM6_MINSIZE int32_t run_live_256_yc(const Z8Xm6HdfParams *in,
                                            const Z8Xm6HdfOutParam *out,
                                            Xm6LiveV2IdmWs *idm,
                                            Xm6LiveV2ExtWs *ext,
                                            const HdfDmaCtx *dma,
                                            Z8Xm6HdfProfile *prof)
{
    uint32_t height  = (uint32_t)in->src.height;
    uint32_t ch      = height >> 1;
    uint32_t gw      = HDF_LIVE_GW;
    uint32_t gh      = (ch + 1U) >> 1;
    uint32_t level   = in->level;
    uint32_t lvl_idx = (level >= 1U && level <= 3U) ? (level - 1U) : 0U;
    uint32_t mono    = in->monochrome ? 1U : 0U;
    const HdfPreset *pr = &k_hdf_presets[level];
    const HdfStylePreset *sp = &k_hdf_style_presets[in->style];

    uint64_t sy_base = in->src.plane_addr[0], sc_base = in->src.plane_addr[1];
    uint64_t dy_base = out->plane_addr[0],    dc_base = out->plane_addr[1];
    uint32_t sy_st   = (uint32_t)in->src.stride[0], sc_st = (uint32_t)in->src.stride[1];
    uint32_t dy_st   = (uint32_t)out->stride[0],    dc_st = (uint32_t)out->stride[1];

    if (prof) {
        prof->engine_used = Z8_XM6_HDF_MODE_LIVE_256_YC;
        prof->grid_b      = 4U;
        prof->s1_step     = 2U;
        prof->gw          = gw;
        prof->gh          = gh;
        prof->r1          = 1U;
        prof->r2          = sp->live_r2b;
        prof->r3          = sp->live_r3b;
    }

    uint64_t c_s1_start = xm6_read_cycles();

    live_init_boost_u16(idm->s1.boost_u16, pr, sp);

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    uint32_t s1_rx_tok[2] = { 0U, 0U };
    if (dma->ops == NULL && gh > 0U) {
        uint32_t hp0 = (1U < ch) ? 1U : 0U;
        if (!mono) {
            nikon_dma_2d_r_nosync(idm->s1.y_rows[0][0], HDF_LIVE_W, sy_base, sy_st, HDF_LIVE_W, hp0 ? 4U : 2U);
            s1_rx_tok[0] = nikon_dma_2d_r_async(idm->s1.c_rows[0][0], HDF_LIVE_W, sc_base, sc_st, HDF_LIVE_W, hp0 ? 2U : 1U);
        } else {
            s1_rx_tok[0] = nikon_dma_2d_r_async(idm->s1.y_rows[0][0], HDF_LIVE_W, sy_base, sy_st, HDF_LIVE_W, hp0 ? 4U : 2U);
        }
    }
#endif

    for (uint32_t gy = 0U; gy < gh; ++gy) {
        uint32_t bank     = gy & 1U;
        uint32_t cy0      = gy * 2U;
        uint32_t has_pair = (cy0 + 1U < ch) ? 1U : 0U;
        uint32_t y_rows_n = has_pair ? 4U : 2U;
        uint32_t c_rows_n = has_pair ? 2U : 1U;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (dma->ops == NULL) {
            nikon_dma_wait(NIKON_DMA_CH_READ, s1_rx_tok[bank]);
            if (gy + 1U < gh) {
                uint32_t nb  = bank ^ 1U;
                uint32_t ncy = (gy + 1U) * 2U;
                uint32_t nhp = (ncy + 1U < ch) ? 1U : 0U;
                if (!mono) {
                    nikon_dma_2d_r_nosync(idm->s1.y_rows[nb][0], HDF_LIVE_W,
                                          sy_base + (uint64_t)(2U * ncy) * sy_st, sy_st, HDF_LIVE_W, nhp ? 4U : 2U);
                    s1_rx_tok[nb] = nikon_dma_2d_r_async(idm->s1.c_rows[nb][0], HDF_LIVE_W,
                                                         sc_base + (uint64_t)ncy * sc_st, sc_st, HDF_LIVE_W, nhp ? 2U : 1U);
                } else {
                    s1_rx_tok[nb] = nikon_dma_2d_r_async(idm->s1.y_rows[nb][0], HDF_LIVE_W,
                                                         sy_base + (uint64_t)(2U * ncy) * sy_st, sy_st, HDF_LIVE_W, nhp ? 4U : 2U);
                }
            }
        } else
#endif
        {
            hdf_dma_2d_r(dma, idm->s1.y_rows[bank][0], HDF_LIVE_W,
                         sy_base + (uint64_t)(2U * cy0) * sy_st, sy_st, HDF_LIVE_W, y_rows_n);
            if (!mono) {
                hdf_dma_2d_r(dma, idm->s1.c_rows[bank][0], HDF_LIVE_W,
                             sc_base + (uint64_t)cy0 * sc_st, sc_st, HDF_LIVE_W, c_rows_n);
            }
        }

        uint32_t slot = gy & (HDF_LIVE_TILE_ROWS - 1U);
        uint32_t cmask = 0U, ymask = 0U;
        live_s1_rowpair_256(idm->s1.y_rows[bank][0], idm->s1.y_rows[bank][1], idm->s1.c_rows[bank][0],
                            has_pair ? idm->s1.y_rows[bank][2] : NULL,
                            has_pair ? idm->s1.y_rows[bank][3] : NULL,
                            (has_pair && !mono) ? idm->s1.c_rows[bank][1] : NULL,
                            idm->s1.boost_u16,
                            idm->s1.gr_tile[slot], idm->s1.gg_tile[slot], idm->s1.gb_tile[slot],
                            idm->s1.r256_tile[slot], idm->s1.g256_tile[slot], idm->s1.b256_tile[slot],
                            &cmask, &ymask, mono, sp->neutrality_q8, sp->skip_srgb_thr);

        ext->c_edge_mask[gy] = cmask;
        ext->y_edge_mask[gy] = ymask;

        /* Batch-flush 16 grid rows in ONE 1D DMA per channel (66 DMA calls instead of 1,020!) */
        if (slot == (HDF_LIVE_TILE_ROWS - 1U) || (gy + 1U) == gh) {
            uint32_t tile_n   = slot + 1U;
            uint32_t gy_base  = gy - slot;
            size_t   goff     = (size_t)gy_base * gw;
            uint32_t g_bytes  = tile_n * gw * 2U;
            uint32_t c_bytes  = tile_n * gw;
            hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_r + goff), idm->s1.gr_tile[0], g_bytes);
            if (!mono) {
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_g + goff), idm->s1.gg_tile[0], g_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_b + goff), idm->s1.gb_tile[0], g_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->r256   + goff), idm->s1.r256_tile[0], c_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->g256   + goff), idm->s1.g256_tile[0], c_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->b256   + goff), idm->s1.b256_tile[0], c_bytes);
            }
        }
    }

    uint64_t c_s2_start = xm6_read_cycles();

    live_run_stage2_common(idm, ext, gh, mono, pr, sp, level, dma);

    uint64_t c_s3_start = xm6_read_cycles();

    const uint16_t *gy_grid = mono ? ext->grid_r : ext->grid_y;
    LiveVCoordStep vc_y;
    live_vcoord_init(&vc_y, ch, gh);

    uint32_t fused_gtile    = (in->fused_flags & Z8_XM6_HDF_FLAG_FUSED_GTILE) ? 1U : 0U;
    uint32_t tee_lbuf       = (in->fused_flags & Z8_XM6_HDF_FLAG_TEE_LBUF) ? 1U : 0U;
    uint32_t tee_post_grain = (in->fused_flags & Z8_XM6_HDF_FLAG_TEE_POST_GRAIN) ? 1U : 0U;
    uint32_t tee_clean_y    = (tee_lbuf && fused_gtile && !tee_post_grain) ? 1U : 0U;
    uint64_t gtile_addr     = ((uint64_t)in->gtile_addr_hi << 32) | (uint64_t)in->gtile_addr_lo;
    uint32_t copy_c_mono    = (mono && dc_base != sc_base && dc_base != 0U && sc_base != 0U) ? 1U : 0U;
    LiveS3WriteCfg wcfg;
    wcfg.dy_base     = dy_base;
    wcfg.dc_base     = dc_base;
    wcfg.tee_y_base  = in->src.plane_addr[2];
    wcfg.tee_c_base  = out->plane_addr[2];
    wcfg.dy_st       = dy_st;
    wcfg.dc_st       = dc_st;
    wcfg.tee_y_st    = (in->src.stride[2] > 0) ? (uint32_t)in->src.stride[2] : HDF_LIVE_W;
    wcfg.tee_c_st    = (out->stride[2] > 0)    ? (uint32_t)out->stride[2]    : HDF_LIVE_W;
    wcfg.width       = HDF_LIVE_W;
    wcfg.mono        = mono;
    wcfg.copy_c_mono = copy_c_mono;
    wcfg.tee_lbuf    = tee_lbuf;

    uint32_t s3_tx_tok[2]  = { 0U, 0U };
    uint32_t s3_tx_pend[2] = { 0U, 0U };
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    uint32_t s3_rx_tok[2] = { 0U, 0U };
    if (dma->ops == NULL && gh > 0U) {
        uint32_t hp0 = (1U < ch) ? 1U : 0U;
        if (fused_gtile) {
            live_nikon_dma_gtile_nosync(idm->s3.gtile_rows[0][0], gtile_addr, 0U, hp0 ? 4U : 2U);
        }
        if (!mono || copy_c_mono) {
            nikon_dma_2d_r_nosync(idm->s3.y_rows[0][0], HDF_LIVE_W, sy_base, sy_st, HDF_LIVE_W, hp0 ? 4U : 2U);
            s3_rx_tok[0] = nikon_dma_2d_r_async(idm->s3.c_rows[0][0], HDF_LIVE_W, sc_base, sc_st, HDF_LIVE_W, hp0 ? 2U : 1U);
        } else {
            s3_rx_tok[0] = nikon_dma_2d_r_async(idm->s3.y_rows[0][0], HDF_LIVE_W, sy_base, sy_st, HDF_LIVE_W, hp0 ? 4U : 2U);
        }
    }
#endif

    for (uint32_t gy = 0U; gy < gh; ++gy) {
        uint32_t bank     = gy & 1U;
        uint32_t cy0      = gy * 2U;
        uint32_t has_pair = (cy0 + 1U < ch) ? 1U : 0U;
        uint32_t y_rows_n = has_pair ? 4U : 2U;
        uint32_t c_rows_n = has_pair ? 2U : 1U;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (dma->ops == NULL) {
            nikon_dma_wait(NIKON_DMA_CH_READ, s3_rx_tok[bank]);
            if (gy + 1U < gh) {
                uint32_t nb  = bank ^ 1U;
                uint32_t ncy = (gy + 1U) * 2U;
                uint32_t nhp = (ncy + 1U < ch) ? 1U : 0U;
                if (s3_tx_pend[nb]) {
                    nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[nb]);
                    s3_tx_pend[nb] = 0U;
                }
                if (fused_gtile) {
                    live_nikon_dma_gtile_nosync(idm->s3.gtile_rows[nb][0], gtile_addr,
                                                2U * ncy, nhp ? 4U : 2U);
                }
                if (!mono || copy_c_mono) {
                    nikon_dma_2d_r_nosync(idm->s3.y_rows[nb][0], HDF_LIVE_W,
                                          sy_base + (uint64_t)(2U * ncy) * sy_st, sy_st, HDF_LIVE_W, nhp ? 4U : 2U);
                    s3_rx_tok[nb] = nikon_dma_2d_r_async(idm->s3.c_rows[nb][0], HDF_LIVE_W,
                                                         sc_base + (uint64_t)ncy * sc_st, sc_st, HDF_LIVE_W, nhp ? 2U : 1U);
                } else {
                    s3_rx_tok[nb] = nikon_dma_2d_r_async(idm->s3.y_rows[nb][0], HDF_LIVE_W,
                                                         sy_base + (uint64_t)(2U * ncy) * sy_st, sy_st, HDF_LIVE_W, nhp ? 4U : 2U);
                }
            }
        } else
#endif
        {
            hdf_dma_2d_r(dma, idm->s3.y_rows[bank][0], HDF_LIVE_W,
                         sy_base + (uint64_t)(2U * cy0) * sy_st, sy_st, HDF_LIVE_W, y_rows_n);
            if (!mono || copy_c_mono) {
                hdf_dma_2d_r(dma, idm->s3.c_rows[bank][0], HDF_LIVE_W,
                             sc_base + (uint64_t)cy0 * sc_st, sc_st, HDF_LIVE_W, c_rows_n);
            }
            if (fused_gtile) {
                live_dma_gtile_rows_sync(dma, idm->s3.gtile_rows[bank][0], gtile_addr, 2U * cy0, y_rows_n);
            }
        }

        uint32_t slot = gy & (HDF_LIVE_TILE_ROWS - 1U);
        /* Batch-prefetch 16 rows of grid_r/g/b, r256/g256/b256, and 18 rows of gy_grid ONCE per 16 rows! */
        uint32_t tile_base = gy & ~(HDF_LIVE_TILE_ROWS - 1U);
        uint32_t y_tile_start = (tile_base > 0U) ? (tile_base - 1U) : 0U;
        uint32_t y_tile_end   = tile_base + HDF_LIVE_TILE_ROWS + 1U;
        if (y_tile_end > gh) y_tile_end = gh;
        if (slot == 0U) {
            uint32_t tile_n  = (gh - tile_base > HDF_LIVE_TILE_ROWS) ? HDF_LIVE_TILE_ROWS : (gh - tile_base);
            size_t   goff    = (size_t)tile_base * gw;
            uint32_t g_bytes = tile_n * gw * 2U;
            uint32_t c_bytes = tile_n * gw;
            if (!mono) {
                hdf_dma_1d_r(dma, idm->s3.gr_tile[0],   (uint64_t)(uintptr_t)(ext->grid_r + goff), g_bytes);
                hdf_dma_1d_r(dma, idm->s3.gg_tile[0],   (uint64_t)(uintptr_t)(ext->grid_g + goff), g_bytes);
                hdf_dma_1d_r(dma, idm->s3.gb_tile[0],   (uint64_t)(uintptr_t)(ext->grid_b + goff), g_bytes);
                hdf_dma_1d_r(dma, idm->s3.r_in_tile[0], (uint64_t)(uintptr_t)(ext->r256   + goff), c_bytes);
                hdf_dma_1d_r(dma, idm->s3.g_in_tile[0], (uint64_t)(uintptr_t)(ext->g256   + goff), c_bytes);
                hdf_dma_1d_r(dma, idm->s3.b_in_tile[0], (uint64_t)(uintptr_t)(ext->b256   + goff), c_bytes);
            }
            uint32_t yn = y_tile_end - y_tile_start;
            hdf_dma_1d_r(dma, idm->s3.gy_tile[0], (uint64_t)(uintptr_t)(gy_grid + (size_t)y_tile_start * gw), yn * gw * 2U);
        }

        if (!mono) {
            /* On single bottom odd row (!has_pair), c_rows[bank][1] is unused scratch never DMA-written! */
            uint8_t *c1_buf = idm->s3.c_rows[bank][1];
            const uint8_t *y2_buf = has_pair ? idm->s3.y_rows[bank][2] : idm->s3.y_rows[bank][0];
            const uint8_t *y3_buf = has_pair ? idm->s3.y_rows[bank][3] : idm->s3.y_rows[bank][1];
            const uint16_t *gr_p = idm->s3.gr_tile[slot];
            const uint16_t *gg_p = idm->s3.gg_tile[slot];
            const uint16_t *gb_p = idm->s3.gb_tile[slot];

            uint32_t emask = ext->c_edge_mask[gy];
            uint32_t ychk  = ext->y_edge_mask[gy] & ~emask;
            if (ychk != 0U) {
                emask |= live_s3_check_schroma_mask(gr_p, gg_p, gb_p, ychk);
            }

            if (emask == 0xFFFFFFFFU) {
                live_s3_chroma_exact_masked(idm->s3.y_rows[bank][0], idm->s3.y_rows[bank][1],
                                            idm->s3.c_rows[bank][0], y2_buf, y3_buf, c1_buf,
                                            gr_p, gg_p, gb_p, idm, emask, lvl_idx, NULL);
            } else {
                if (emask != 0U) {
                    live_s3_chroma_exact_masked(idm->s3.y_rows[bank][0], idm->s3.y_rows[bank][1],
                                                idm->s3.c_rows[bank][0], y2_buf, y3_buf, c1_buf,
                                                gr_p, gg_p, gb_p, idm, emask, lvl_idx, idm->s3.exact_uv);
                }
                live_s3_chroma_fast_256(idm->s3.r_in_tile[slot], idm->s3.g_in_tile[slot], idm->s3.b_in_tile[slot],
                                        gr_p, gg_p, gb_p,
                                        idm->s3.u_tmp,
                                        idm->s3.r_out, idm->s3.g_out, idm->s3.b_out,
                                        idm->s3.c_rows[bank][0], c1_buf, lvl_idx);
                if (emask != 0U) {
                    uint32_t m = emask, i = 0U;
                    while (m != 0U) {
                        uint32_t k = ctz32_portable(m);
                        m &= m - 1U;
                        uint32_t boff = k << 5;
                        const uint8_t *src = idm->s3.exact_uv + (size_t)i * 64U;
                        *(uchar32 *)(idm->s3.c_rows[bank][0] + boff) = *(const uchar32 *)src;
                        *(uchar32 *)(c1_buf + boff) = *(const uchar32 *)(src + 32U);
                        ++i;
                    }
                }
            }
        }

        uint32_t gy0, gy1, fy;
        live_vcoord_next(&vc_y, &gy0, &gy1, &fy);
        const uint16_t *gy0_p, *gy1_p;
        if (gy0 >= y_tile_start && gy0 < y_tile_end) {
            gy0_p = idm->s3.gy_tile[gy0 - y_tile_start];
        } else {
            hdf_dma_1d_r(dma, idm->s3.gy_r0_fb, (uint64_t)(uintptr_t)(gy_grid + (size_t)gy0 * gw), gw * 2U);
            gy0_p = idm->s3.gy_r0_fb;
        }
        if (gy1 >= y_tile_start && gy1 < y_tile_end) {
            gy1_p = idm->s3.gy_tile[gy1 - y_tile_start];
        } else {
            hdf_dma_1d_r(dma, idm->s3.gy_r1_fb, (uint64_t)(uintptr_t)(gy_grid + (size_t)gy1 * gw), gw * 2U);
            gy1_p = idm->s3.gy_r1_fb;
        }
        live_s3_comp_y_rowpair(gy0_p, gy1_p, idm->s3.vrow_y_256, idm->s3.vrow_y_1024,
                               idm->s3.u_tmp, idm->s3.y_rows[bank][0], idm->s3.y_rows[bank][1], fy, lvl_idx);
        if (prof) prof->total_s3_tiles += 2U;

        if (has_pair) {
            live_vcoord_next(&vc_y, &gy0, &gy1, &fy);
            if (gy0 >= y_tile_start && gy0 < y_tile_end) {
                gy0_p = idm->s3.gy_tile[gy0 - y_tile_start];
            } else {
                hdf_dma_1d_r(dma, idm->s3.gy_r0_fb, (uint64_t)(uintptr_t)(gy_grid + (size_t)gy0 * gw), gw * 2U);
                gy0_p = idm->s3.gy_r0_fb;
            }
            if (gy1 >= y_tile_start && gy1 < y_tile_end) {
                gy1_p = idm->s3.gy_tile[gy1 - y_tile_start];
            } else {
                hdf_dma_1d_r(dma, idm->s3.gy_r1_fb, (uint64_t)(uintptr_t)(gy_grid + (size_t)gy1 * gw), gw * 2U);
                gy1_p = idm->s3.gy_r1_fb;
            }
            live_s3_comp_y_rowpair(gy0_p, gy1_p, idm->s3.vrow_y_256, idm->s3.vrow_y_1024,
                                   idm->s3.u_tmp, idm->s3.y_rows[bank][2], idm->s3.y_rows[bank][3], fy, lvl_idx);
            if (prof) prof->total_s3_tiles += 2U;
        }

        if (fused_gtile) {
            live_s3_apply_gtile_rows(idm->s3.y_rows[bank][0],
                                     idm->s3.pre_grain_y[bank][0],
                                     idm->s3.gtile_rows[bank][0],
                                     HDF_LIVE_W, 2U * cy0, y_rows_n, tee_clean_y);
        }
        const uint8_t *tee_y_src = tee_clean_y ? idm->s3.pre_grain_y[bank][0] : idm->s3.y_rows[bank][0];
        live_s3_writeback_strip(&wcfg, dma, cy0, c_rows_n, y_rows_n,
                                idm->s3.y_rows[bank][0], idm->s3.c_rows[bank][0], tee_y_src,
                                &s3_tx_tok[bank], &s3_tx_pend[bank]);
    }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    if (dma->ops == NULL) {
        if (s3_tx_pend[0]) nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[0]);
        if (s3_tx_pend[1]) nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[1]);
    }
#endif

    uint64_t c_end = xm6_read_cycles();
    if (prof) {
        prof->stage1_cycles = (c_s2_start >= c_s1_start) ? (c_s2_start - c_s1_start) : 0ULL;
        prof->stage2_cycles = (c_s3_start >= c_s2_start) ? (c_s3_start - c_s2_start) : 0ULL;
        prof->stage3_cycles = (c_end >= c_s3_start)      ? (c_end - c_s3_start)      : 0ULL;
        prof->total_cycles  = (c_end >= c_s1_start)      ? (c_end - c_s1_start)      : 0ULL;
    }

    return Z8_XM6_DSP_OK;
}

static XM6_MINSIZE int32_t run_live_evf_256_yc(const Z8Xm6HdfParams *in,
                                               const Z8Xm6HdfOutParam *out,
                                               Xm6LiveV2IdmWs *idm,
                                               Xm6LiveV2ExtWs *ext,
                                               const HdfDmaCtx *dma,
                                               Z8Xm6HdfProfile *prof)
{
    uint32_t height  = (uint32_t)in->src.height;
    uint32_t ch      = height >> 1;
    uint32_t gw      = HDF_LIVE_GW;
    uint32_t gh      = (ch == 425U) ? 170U : 171U;
    uint32_t level   = in->level;
    uint32_t lvl_idx = (level >= 1U && level <= 3U) ? (level - 1U) : 0U;
    uint32_t mono    = in->monochrome ? 1U : 0U;
    const HdfPreset *pr = &k_hdf_presets[level];
    const HdfStylePreset *sp = &k_hdf_style_presets[in->style];

    uint64_t sy_base = in->src.plane_addr[0], sc_base = in->src.plane_addr[1];
    uint64_t dy_base = out->plane_addr[0],    dc_base = out->plane_addr[1];
    uint32_t sy_st   = (uint32_t)in->src.stride[0], sc_st = (uint32_t)in->src.stride[1];
    uint32_t dy_st   = (uint32_t)out->stride[0],    dc_st = (uint32_t)out->stride[1];

    if (prof) {
        prof->engine_used = Z8_XM6_HDF_MODE_LIVE_EVF_256_YC;
        prof->grid_b      = 5U;
        prof->s1_step     = 2U;
        prof->gw          = gw;
        prof->gh          = gh;
        prof->r1          = 1U;
        prof->r2          = sp->live_r2b;
        prof->r3          = sp->live_r3b;
    }

    uint64_t c_s1_start = xm6_read_cycles();

    live_evf_init_perm_tbls(&idm->s1_evf.perm);

    live_init_boost_u16(idm->s1_evf.boost_u16, pr, sp);

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    uint32_t s1_rx_tok[2] = { 0U, 0U };
    if (dma->ops == NULL && gh > 0U) {
        uint32_t ncr0 = xm6_udiv32(ch, gh);
        if (!mono) {
            nikon_dma_2d_r_nosync(idm->s1_evf.y_rows[0][0], HDF_EVF_W, sy_base, sy_st, HDF_EVF_W, 2U * ncr0);
            s1_rx_tok[0] = nikon_dma_2d_r_async(idm->s1_evf.c_rows[0][0], HDF_EVF_W, sc_base, sc_st, HDF_EVF_W, ncr0);
        } else {
            s1_rx_tok[0] = nikon_dma_2d_r_async(idm->s1_evf.y_rows[0][0], HDF_EVF_W, sy_base, sy_st, HDF_EVF_W, 2U * ncr0);
        }
    }
#endif

    for (uint32_t gy = 0U; gy < gh; ++gy) {
        uint32_t bank    = gy & 1U;
        uint32_t cy0     = xm6_udiv32(gy * ch, gh);
        uint32_t cy1     = xm6_udiv32((gy + 1U) * ch, gh);
        uint32_t n_crows = cy1 - cy0;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (dma->ops == NULL) {
            nikon_dma_wait(NIKON_DMA_CH_READ, s1_rx_tok[bank]);
            if (gy + 1U < gh) {
                uint32_t nb   = bank ^ 1U;
                uint32_t ncy0 = cy1;
                uint32_t ncy1 = xm6_udiv32((gy + 2U) * ch, gh);
                uint32_t ncr  = ncy1 - ncy0;
                if (!mono) {
                    nikon_dma_2d_r_nosync(idm->s1_evf.y_rows[nb][0], HDF_EVF_W,
                                          sy_base + (uint64_t)(2U * ncy0) * sy_st, sy_st, HDF_EVF_W, 2U * ncr);
                    s1_rx_tok[nb] = nikon_dma_2d_r_async(idm->s1_evf.c_rows[nb][0], HDF_EVF_W,
                                                         sc_base + (uint64_t)ncy0 * sc_st, sc_st, HDF_EVF_W, ncr);
                } else {
                    s1_rx_tok[nb] = nikon_dma_2d_r_async(idm->s1_evf.y_rows[nb][0], HDF_EVF_W,
                                                         sy_base + (uint64_t)(2U * ncy0) * sy_st, sy_st, HDF_EVF_W, 2U * ncr);
                }
            }
        } else
#endif
        {
            hdf_dma_2d_r(dma, idm->s1_evf.y_rows[bank][0], HDF_EVF_W,
                         sy_base + (uint64_t)(2U * cy0) * sy_st, sy_st, HDF_EVF_W, 2U * n_crows);
            if (!mono) {
                hdf_dma_2d_r(dma, idm->s1_evf.c_rows[bank][0], HDF_EVF_W,
                             sc_base + (uint64_t)cy0 * sc_st, sc_st, HDF_EVF_W, n_crows);
            }
        }

        uint32_t slot = gy & (HDF_LIVE_TILE_ROWS - 1U);
        uint32_t cmask = 0U, ymask = 0U;
        live_evf_s1_rowgroup_256(idm, bank, n_crows,
                                 idm->s1_evf.gr_tile[slot], idm->s1_evf.gg_tile[slot], idm->s1_evf.gb_tile[slot],
                                 idm->s1_evf.r256_tile[slot], idm->s1_evf.g256_tile[slot], idm->s1_evf.b256_tile[slot],
                                 &cmask, &ymask, mono, sp->neutrality_q8, sp->skip_srgb_thr);

        ext->c_edge_mask[gy] = cmask;
        ext->y_edge_mask[gy] = ymask;

        if (slot == (HDF_LIVE_TILE_ROWS - 1U) || (gy + 1U) == gh) {
            uint32_t tile_n  = slot + 1U;
            uint32_t gy_base = gy - slot;
            size_t   goff    = (size_t)gy_base * gw;
            uint32_t g_bytes = tile_n * gw * 2U;
            uint32_t c_bytes = tile_n * gw;
            hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_r + goff), idm->s1_evf.gr_tile[0], g_bytes);
            if (!mono) {
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_g + goff), idm->s1_evf.gg_tile[0], g_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_b + goff), idm->s1_evf.gb_tile[0], g_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->r256   + goff), idm->s1_evf.r256_tile[0], c_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->g256   + goff), idm->s1_evf.g256_tile[0], c_bytes);
                hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->b256   + goff), idm->s1_evf.b256_tile[0], c_bytes);
            }
        }
    }

    uint64_t c_s2_start = xm6_read_cycles();

    live_run_stage2_common(idm, ext, gh, mono, pr, sp, level, dma);

    uint64_t c_s3_start = xm6_read_cycles();

    live_evf_init_perm_tbls(&idm->s3_evf.perm);

    const uint16_t *gy_grid = mono ? ext->grid_r : ext->grid_y;
    LiveVCoordStep vc_y;
    live_vcoord_init(&vc_y, ch, gh);

    uint32_t fused_gtile    = (in->fused_flags & Z8_XM6_HDF_FLAG_FUSED_GTILE) ? 1U : 0U;
    uint32_t tee_lbuf       = (in->fused_flags & Z8_XM6_HDF_FLAG_TEE_LBUF) ? 1U : 0U;
    uint32_t tee_post_grain = (in->fused_flags & Z8_XM6_HDF_FLAG_TEE_POST_GRAIN) ? 1U : 0U;
    uint32_t tee_clean_y    = (tee_lbuf && fused_gtile && !tee_post_grain) ? 1U : 0U;
    uint64_t gtile_addr     = ((uint64_t)in->gtile_addr_hi << 32) | (uint64_t)in->gtile_addr_lo;
    uint32_t copy_c_mono    = (mono && dc_base != sc_base && dc_base != 0U && sc_base != 0U) ? 1U : 0U;
    LiveS3WriteCfg wcfg;
    wcfg.dy_base     = dy_base;
    wcfg.dc_base     = dc_base;
    wcfg.tee_y_base  = in->src.plane_addr[2];
    wcfg.tee_c_base  = out->plane_addr[2];
    wcfg.dy_st       = dy_st;
    wcfg.dc_st       = dc_st;
    wcfg.tee_y_st    = (in->src.stride[2] > 0) ? (uint32_t)in->src.stride[2] : HDF_EVF_W;
    wcfg.tee_c_st    = (out->stride[2] > 0)    ? (uint32_t)out->stride[2]    : HDF_EVF_W;
    wcfg.width       = HDF_EVF_W;
    wcfg.mono        = mono;
    wcfg.copy_c_mono = copy_c_mono;
    wcfg.tee_lbuf    = tee_lbuf;

    uint32_t s3_tx_tok[2]  = { 0U, 0U };
    uint32_t s3_tx_pend[2] = { 0U, 0U };
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    uint32_t s3_rx_tok[2] = { 0U, 0U };
    if (dma->ops == NULL && gh > 0U) {
        uint32_t ncr0 = xm6_udiv32(ch, gh);
        if (fused_gtile) {
            live_nikon_dma_gtile_nosync(idm->s3_evf.gtile_rows[0][0], gtile_addr, 0U, 2U * ncr0);
        }
        if (!mono || copy_c_mono) {
            nikon_dma_2d_r_nosync(idm->s3_evf.y_rows[0][0], HDF_EVF_W, sy_base, sy_st, HDF_EVF_W, 2U * ncr0);
            s3_rx_tok[0] = nikon_dma_2d_r_async(idm->s3_evf.c_rows[0][0], HDF_EVF_W, sc_base, sc_st, HDF_EVF_W, ncr0);
        } else {
            s3_rx_tok[0] = nikon_dma_2d_r_async(idm->s3_evf.y_rows[0][0], HDF_EVF_W, sy_base, sy_st, HDF_EVF_W, 2U * ncr0);
        }
    }
#endif

    for (uint32_t gy = 0U; gy < gh; ++gy) {
        uint32_t bank    = gy & 1U;
        uint32_t cy0     = xm6_udiv32(gy * ch, gh);
        uint32_t cy1     = xm6_udiv32((gy + 1U) * ch, gh);
        uint32_t n_crows = cy1 - cy0;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (dma->ops == NULL) {
            nikon_dma_wait(NIKON_DMA_CH_READ, s3_rx_tok[bank]);
            if (gy + 1U < gh) {
                uint32_t nb   = bank ^ 1U;
                uint32_t ncy0 = cy1;
                uint32_t ncy1 = xm6_udiv32((gy + 2U) * ch, gh);
                uint32_t ncr  = ncy1 - ncy0;
                if (s3_tx_pend[nb]) {
                    nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[nb]);
                    s3_tx_pend[nb] = 0U;
                }
                if (fused_gtile) {
                    live_nikon_dma_gtile_nosync(idm->s3_evf.gtile_rows[nb][0], gtile_addr,
                                                2U * ncy0, 2U * ncr);
                }
                if (!mono || copy_c_mono) {
                    nikon_dma_2d_r_nosync(idm->s3_evf.y_rows[nb][0], HDF_EVF_W,
                                          sy_base + (uint64_t)(2U * ncy0) * sy_st, sy_st, HDF_EVF_W, 2U * ncr);
                    s3_rx_tok[nb] = nikon_dma_2d_r_async(idm->s3_evf.c_rows[nb][0], HDF_EVF_W,
                                                         sc_base + (uint64_t)ncy0 * sc_st, sc_st, HDF_EVF_W, ncr);
                } else {
                    s3_rx_tok[nb] = nikon_dma_2d_r_async(idm->s3_evf.y_rows[nb][0], HDF_EVF_W,
                                                         sy_base + (uint64_t)(2U * ncy0) * sy_st, sy_st, HDF_EVF_W, 2U * ncr);
                }
            }
        } else
#endif
        {
            hdf_dma_2d_r(dma, idm->s3_evf.y_rows[bank][0], HDF_EVF_W,
                         sy_base + (uint64_t)(2U * cy0) * sy_st, sy_st, HDF_EVF_W, 2U * n_crows);
            if (!mono || copy_c_mono) {
                hdf_dma_2d_r(dma, idm->s3_evf.c_rows[bank][0], HDF_EVF_W,
                             sc_base + (uint64_t)cy0 * sc_st, sc_st, HDF_EVF_W, n_crows);
            }
            if (fused_gtile) {
                live_dma_gtile_rows_sync(dma, idm->s3_evf.gtile_rows[bank][0], gtile_addr, 2U * cy0, 2U * n_crows);
            }
        }

        uint32_t slot = gy & (HDF_LIVE_TILE_ROWS - 1U);
        uint32_t tile_base = gy & ~(HDF_LIVE_TILE_ROWS - 1U);
        uint32_t y_tile_start = (tile_base > 0U) ? (tile_base - 1U) : 0U;
        uint32_t y_tile_end   = tile_base + HDF_LIVE_TILE_ROWS + 1U;
        if (y_tile_end > gh) y_tile_end = gh;
        if (slot == 0U) {
            uint32_t tile_n  = (gh - tile_base > HDF_LIVE_TILE_ROWS) ? HDF_LIVE_TILE_ROWS : (gh - tile_base);
            size_t   goff    = (size_t)tile_base * gw;
            uint32_t g_bytes = tile_n * gw * 2U;
            uint32_t c_bytes = tile_n * gw;
            if (!mono) {
                hdf_dma_1d_r(dma, idm->s3_evf.gr_tile[0],   (uint64_t)(uintptr_t)(ext->grid_r + goff), g_bytes);
                hdf_dma_1d_r(dma, idm->s3_evf.gg_tile[0],   (uint64_t)(uintptr_t)(ext->grid_g + goff), g_bytes);
                hdf_dma_1d_r(dma, idm->s3_evf.gb_tile[0],   (uint64_t)(uintptr_t)(ext->grid_b + goff), g_bytes);
                hdf_dma_1d_r(dma, idm->s3_evf.r_in_tile[0], (uint64_t)(uintptr_t)(ext->r256   + goff), c_bytes);
                hdf_dma_1d_r(dma, idm->s3_evf.g_in_tile[0], (uint64_t)(uintptr_t)(ext->g256   + goff), c_bytes);
                hdf_dma_1d_r(dma, idm->s3_evf.b_in_tile[0], (uint64_t)(uintptr_t)(ext->b256   + goff), c_bytes);
            }
            uint32_t yn = y_tile_end - y_tile_start;
            hdf_dma_1d_r(dma, idm->s3_evf.gy_tile[0], (uint64_t)(uintptr_t)(gy_grid + (size_t)y_tile_start * gw), yn * gw * 2U);
        }

        if (!mono) {
            uint32_t emask = ext->c_edge_mask[gy];
            uint32_t ychk  = ext->y_edge_mask[gy] & ~emask;
            if (ychk != 0U) {
                emask |= live_s3_check_schroma_mask(idm->s3_evf.gr_tile[slot],
                                                    idm->s3_evf.gg_tile[slot],
                                                    idm->s3_evf.gb_tile[slot], ychk);
            }
            if (emask != 0xFFFFFFFFU) {
                live_evf_s3_chroma_fast_256(idm, bank, slot, n_crows, emask, lvl_idx);
            }
            if (emask != 0U) {
                live_evf_s3_chroma_exact_masked(idm, bank, slot, n_crows, emask, lvl_idx);
            }
        }

        for (uint32_t r = 0U; r < n_crows; ++r) {
            uint32_t gy0, gy1, fy;
            live_vcoord_next(&vc_y, &gy0, &gy1, &fy);
            const uint16_t *gy0_p, *gy1_p;
            if (gy0 >= y_tile_start && gy0 < y_tile_end) {
                gy0_p = idm->s3_evf.gy_tile[gy0 - y_tile_start];
            } else {
                hdf_dma_1d_r(dma, idm->s3_evf.gy_r0_fb, (uint64_t)(uintptr_t)(gy_grid + (size_t)gy0 * gw), gw * 2U);
                gy0_p = idm->s3_evf.gy_r0_fb;
            }
            if (gy1 >= y_tile_start && gy1 < y_tile_end) {
                gy1_p = idm->s3_evf.gy_tile[gy1 - y_tile_start];
            } else {
                hdf_dma_1d_r(dma, idm->s3_evf.gy_r1_fb, (uint64_t)(uintptr_t)(gy_grid + (size_t)gy1 * gw), gw * 2U);
                gy1_p = idm->s3_evf.gy_r1_fb;
            }
            live_evf_s3_comp_y_rowpair(gy0_p, gy1_p, idm,
                                       idm->s3_evf.y_rows[bank][2U * r],
                                       idm->s3_evf.y_rows[bank][2U * r + 1U],
                                       fy, lvl_idx);
            if (prof) prof->total_s3_tiles += 2U;
        }

        if (fused_gtile) {
            live_s3_apply_gtile_rows(idm->s3_evf.y_rows[bank][0],
                                     idm->s3_evf.pre_grain_y[bank][0],
                                     idm->s3_evf.gtile_rows[bank][0],
                                     HDF_EVF_W, 2U * cy0, 2U * n_crows, tee_clean_y);
        }
        const uint8_t *tee_y_src = tee_clean_y ? idm->s3_evf.pre_grain_y[bank][0] : idm->s3_evf.y_rows[bank][0];
        live_s3_writeback_strip(&wcfg, dma, cy0, n_crows, 2U * n_crows,
                                idm->s3_evf.y_rows[bank][0], idm->s3_evf.c_rows[bank][0], tee_y_src,
                                &s3_tx_tok[bank], &s3_tx_pend[bank]);
    }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    if (dma->ops == NULL) {
        if (s3_tx_pend[0]) nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[0]);
        if (s3_tx_pend[1]) nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[1]);
    }
#endif

    uint64_t c_end = xm6_read_cycles();
    if (prof) {
        prof->stage1_cycles = (c_s2_start >= c_s1_start) ? (c_s2_start - c_s1_start) : 0ULL;
        prof->stage2_cycles = (c_s3_start >= c_s2_start) ? (c_s3_start - c_s2_start) : 0ULL;
        prof->stage3_cycles = (c_end >= c_s3_start)      ? (c_end - c_s3_start)      : 0ULL;
        prof->total_cycles  = (c_end >= c_s1_start)      ? (c_end - c_s1_start)      : 0ULL;
    }

    return Z8_XM6_DSP_OK;
}
#endif /* defined(__cevaxm6__) */

/* ============================================================================
 * Engine B: STILL_GENERAL (up to 45.4MP 8256x5504 NV16/NV12) — 256-bit SIMD
 * ============================================================================ */

#define HDF_STILL_GRAIN_M_MAX       83U
#define HDF_STILL_GRAIN_MAP_CAP     6912U /* >= 83*83 = 6889, 32B aligned */
#define HDF_STILL_GRAIN_IDX_LEN     1472U
#define HDF_STILL_GRAIN_TILE_W      1024U
#define HDF_STILL_GRAIN_ROW_PAD     32U
#define HDF_STILL_GRAIN_RING_STRIDE 1088U /* 32 left + 1024 + 32 right, 32B aligned */
#define HDF_STILL_GRAIN_IN_STRIDE   1120U /* 32 left + 1056 hdf + 32 right, 32B aligned */
#define HDF_STILL_GRAIN_HALO_MAX_H  2048U /* left_halo[2048][4] = 8,192 B */

typedef struct {
    uint32_t magic;            /* Z8_XM6_HDF_STILL_EXT_MAGIC ("S12P") */
    uint32_t width;
    uint32_t height;
    uint32_t gw;
    uint32_t gh;
    uint32_t gws;
    uint32_t ch_nz[3];
    uint32_t level_mono;       /* level | (mono << 8) | (is_nv12 << 16) */
    uint32_t grain_halo_y_end; /* 0xFFFFFFFFU or y_end of saved top-halo rows */
    uint32_t grain_halo_bank;  /* 0 or 1: ext->grain_top_halo ping-pong bank */
    uint32_t reserved[4];      /* pad to 64 B */
} Xm6StillPersistHdr;

typedef char z8_hdf_v2_chk_shdr[(sizeof(Xm6StillPersistHdr) == 64U) ? 1 : -1];

typedef struct {
    uint16_t           grid_r[HDF_GRID_N0_CAP];
    uint16_t           grid_g[HDF_GRID_N0_CAP];
    uint16_t           grid_b[HDF_GRID_N0_CAP];
    Xm6StillPersistHdr hdr;
    uint8_t            grain_top_halo[2][4][Z8_XM6_HDF_MAX_WIDTH];
} Xm6StillV2ExtWs;

typedef union {
    struct {
        /* 3-Bank Stage 1 IDM Layout: ZERO y||c bank conflicts in row_is_exact_zero & energy extract! */
        union {
            struct {
                /* Bank 0 (0x00000..0x0FFFF): y_line[2], r/g/b_row (~41.3 KiB) */
                uint8_t  y_line[2][Z8_XM6_HDF_MAX_WIDTH]  XM6_ALIGN32;
                uint8_t  r_row[Z8_XM6_HDF_MAX_WIDTH]      XM6_ALIGN32;
                uint8_t  g_row[Z8_XM6_HDF_MAX_WIDTH]      XM6_ALIGN32;
                uint8_t  b_row[Z8_XM6_HDF_MAX_WIDTH]      XM6_ALIGN32;
            };
            uint8_t _s1_b0[65536U];
        };
        union {
            struct {
                /* Bank 1 (0x10000..0x1FFFF): c_line[2], lr_row, lg_row (~49.5 KiB) */
                uint8_t  c_line[2][Z8_XM6_HDF_MAX_WIDTH]  XM6_ALIGN32;
                uint16_t lr_row[Z8_XM6_HDF_MAX_WIDTH]     XM6_ALIGN32;
                uint16_t lg_row[Z8_XM6_HDF_MAX_WIDTH]     XM6_ALIGN32;
            };
            uint8_t _s1_b1[65536U];
        };
        /* Bank 2 (0x20000..0x2FFFF): lb_row, acc_r/g/b, gr/gg/gb_row (~22.8 KiB) */
        uint16_t lb_row[Z8_XM6_HDF_MAX_WIDTH]     XM6_ALIGN32;
        uint32_t acc_r[HDF_GRID_MAX_STRIDE]       XM6_ALIGN32;
        uint32_t acc_g[HDF_GRID_MAX_STRIDE]       XM6_ALIGN32;
        uint32_t acc_b[HDF_GRID_MAX_STRIDE]       XM6_ALIGN32;
        uint16_t gr_row[HDF_GRID_MAX_STRIDE]      XM6_ALIGN32;
        uint16_t gg_row[HDF_GRID_MAX_STRIDE]      XM6_ALIGN32;
        uint16_t gb_row[HDF_GRID_MAX_STRIDE]      XM6_ALIGN32;
    } s1;

    struct {
        uint16_t grid_ch[HDF_GRID_N0_CAP]         XM6_ALIGN32;
        uint16_t lvl1[HDF_GRID_N1_CAP]            XM6_ALIGN32;
        uint16_t lvl2[HDF_GRID_N2_CAP]            XM6_ALIGN32;
        union {
            struct {
                uint32_t hblur_sum[HDF_GRID_MAX_STRIDE + 32U] XM6_ALIGN32;
                uint32_t vblur_sum[HDF_GRID_MAX_STRIDE]       XM6_ALIGN32;
                uint16_t vblur_ring[HDF_VBLUR_RING_SLOTS][HDF_GRID_MAX_STRIDE] XM6_ALIGN32;
            } blur;
            struct {
                uint16_t gx1[HDF_GRID_MAX_STRIDE];
                uint8_t  fx1[HDF_GRID_MAX_STRIDE];
                uint16_t gx2[HDF_GRID_MAX_STRIDE];
                uint8_t  fx2[HDF_GRID_MAX_STRIDE];
                uint16_t vrow1[HDF_GRID_MAX_STRIDE + HDF_VROW_PAD];
                uint16_t vrow2[HDF_GRID_MAX_STRIDE + HDF_VROW_PAD];
                uint16_t s2_row[HDF_GRID_MAX_STRIDE];
                uint16_t s3_row[HDF_GRID_MAX_STRIDE];
            } blend;
        } work;
    } s2;

    struct {
        /* 64 KiB 3-Bank IDM Layout -> ZERO LS0||LS1 bank-conflict stalls across ALL Stage 3 kernels! */
        union {
            struct {
                /* Bank 0 (0x00000..0x0FFFF): y_strip/fg, tile_rgb_in, gx_rel, gx_blk, vrow_r, g*_r0, dcb_stash (~59.2 KiB) */
                union {
                    uint8_t y_strip[2][2][Z8_XM6_HDF_MAX_WIDTH];
                    struct {
                        uint8_t hy_ring[8][HDF_STILL_GRAIN_TILE_W];
                        uint8_t in_y[2][HDF_STILL_GRAIN_IN_STRIDE];
                        uint8_t out_y[2][HDF_STILL_GRAIN_TILE_W];
                        uint8_t left_halo[HDF_STILL_GRAIN_HALO_MAX_H][4];
                        union {
                            uint8_t u8[5][HDF_STILL_GRAIN_RING_STRIDE];
                            int8_t  s8[5][HDF_STILL_GRAIN_RING_STRIDE];
                            int16_t s16[5][HDF_STILL_GRAIN_RING_STRIDE];
                        } ring1;
                    } fg;
                } XM6_ALIGN32;
                uint8_t  tile_rgb_in[3][HDF_STILL_TILE_PX]          XM6_ALIGN32;
                uint8_t  gx_rel[Z8_XM6_HDF_MAX_WIDTH]               XM6_ALIGN32;
                uint16_t gx_blk[(Z8_XM6_HDF_MAX_WIDTH + 31U) / 32U] XM6_ALIGN32;
                uint16_t vrow_r[HDF_GRID_MAX_STRIDE + HDF_VROW_PAD] XM6_ALIGN32;
                uint16_t gr_r0[HDF_GRID_MAX_STRIDE]                 XM6_ALIGN32;
                uint16_t gg_r0[HDF_GRID_MAX_STRIDE]                 XM6_ALIGN32;
                uint16_t gb_r0[HDF_GRID_MAX_STRIDE]                 XM6_ALIGN32;
                int16_t  dcb_stash[Z8_XM6_HDF_MAX_WIDTH / 2U]       XM6_ALIGN32;
            };
            uint8_t _b0_span[65536U];
        };
        union {
            struct {
                /* Bank 1 (0x10000..0x1FFFF): c_strip/fg1, tile_s, tile_rgb_out, vrow_g, g*_r1, dcr_stash (~62.7 KiB) */
                union {
                    uint8_t c_strip[2][2][Z8_XM6_HDF_MAX_WIDTH];
                    struct {
                        uint8_t in_c[2][HDF_STILL_GRAIN_IN_STRIDE];
                        uint8_t out_c[2][HDF_STILL_GRAIN_TILE_W];
                        union {
                            uint8_t u8[5][HDF_STILL_GRAIN_RING_STRIDE];
                            int8_t  s8[5][HDF_STILL_GRAIN_RING_STRIDE];
                            int16_t s16[5][HDF_STILL_GRAIN_RING_STRIDE];
                        } ring2;
                    } fg1;
                } XM6_ALIGN32;
                uint16_t tile_s[3][HDF_STILL_TILE_PX]               XM6_ALIGN32;
                uint8_t  tile_rgb_out[3][HDF_STILL_TILE_PX]         XM6_ALIGN32;
                uint16_t vrow_g[HDF_GRID_MAX_STRIDE + HDF_VROW_PAD] XM6_ALIGN32;
                uint16_t gr_r1[HDF_GRID_MAX_STRIDE]                 XM6_ALIGN32;
                uint16_t gg_r1[HDF_GRID_MAX_STRIDE]                 XM6_ALIGN32;
                uint16_t gb_r1[HDF_GRID_MAX_STRIDE]                 XM6_ALIGN32;
                int16_t  dcr_stash[Z8_XM6_HDF_MAX_WIDTH / 2U]       XM6_ALIGN32;
            };
            uint8_t _b1_span[65536U];
        };
        /* Bank 2 (0x20000..0x2FFFF): fx15_arr, tile_u, vrow_b, gx_arr + fused grain tables (~56.0 KiB) */
        int16_t  fx15_arr[Z8_XM6_HDF_MAX_WIDTH]                     XM6_ALIGN32;
        uint16_t tile_u[HDF_STILL_TILE_PX]                          XM6_ALIGN32;
        uint16_t vrow_b[HDF_GRID_MAX_STRIDE + HDF_VROW_PAD]         XM6_ALIGN32;
        uint16_t gx_arr[Z8_XM6_HDF_MAX_WIDTH]                       XM6_ALIGN32;
        int16_t  grain_map[HDF_STILL_GRAIN_MAP_CAP]                 XM6_ALIGN32;
        uint8_t  g_idx_lut[HDF_STILL_GRAIN_IDX_LEN + 32U]           XM6_ALIGN32;
        uint8_t  g_tone_lut[256]                                    XM6_ALIGN32;
        union {
            int8_t  s8[HDF_STILL_GRAIN_TILE_W + 32U];
            int16_t s16[HDF_STILL_GRAIN_TILE_W + 32U];
        } g_stage_out                                               XM6_ALIGN32;
        uint32_t g_seed_jump[32];
        uint32_t g_gf2_a[32];
        uint32_t g_gf2_b[32];
    } s3;
} Xm6StillV2IdmWs;

typedef char z8_hdf_v2_chk_still_ext[(sizeof(Xm6StillV2ExtWs) <= (Z8_XM6_HDF_EXT_BYTES - 64U)) ? 1 : -1];
typedef char z8_hdf_v2_chk_still_idm[(sizeof(Xm6StillV2IdmWs) <= Z8_XM6_HDF_IDM_BYTES) ? 1 : -1];

/* 8-lane exact 32-bit VPU upsample coordinate map (ZERO 64-bit __muldi3/__udivdi3!) */
static XM6_MINSIZE void still_build_upsample_map_u8(uint32_t dst_len, uint32_t src_len,
                                                     uint16_t * XM6_RESTRICT gx_arr,
                                                     uint8_t * XM6_RESTRICT fx_arr)
{
    if (src_len <= 1U) {
        memset(gx_arr, 0, (size_t)dst_len * sizeof(uint16_t));
        memset(fx_arr, 0, (size_t)dst_len);
        return;
    }
    uint32_t den       = 2U * dst_len;
    uint32_t right_lim = (2U * src_len - 1U) * dst_len;
    uint32_t inv_den   = xm6_rcp_u32_plus1(den);
    uint32_t x         = 0U;

#if defined(__cevaxm6__)
    const uint8 v_dst   = (uint8)dst_len;
    const uint8 v_rlim  = (uint8)right_lim;
    const uint8 v_step8 = (uint8)(16U * src_len);
    const uint8 v_one   = (uint8)1U;
    const uint8 v_255   = (uint8)255U;
    uint8 vp = vmpy(*(const uint8 *)xm6_cp_ptr()->ramp_odd8, src_len, (unsigned char)0U);

    XM6_NO_UNROLL
    for (; x + 16U <= dst_len; x += 16U) {
        uint8 pc0 = vmin(vmax(vp, v_dst), v_rlim);
        uint8 n0  = (uint8)vshiftl((uint8)(pc0 - v_dst), (char)8) + v_dst;
        uint8 q0  = vmpy(msb, n0, inv_den);
        uint8 pr0 = vmpy(q0, den, (unsigned char)0U);
        q0 = (uint8)vcmpmov(gt, pr0, n0, (uint8)(q0 - v_one), q0);
        vp = vp + v_step8;

        uint8 pc1 = vmin(vmax(vp, v_dst), v_rlim);
        uint8 n1  = (uint8)vshiftl((uint8)(pc1 - v_dst), (char)8) + v_dst;
        uint8 q1  = vmpy(msb, n1, inv_den);
        uint8 pr1 = vmpy(q1, den, (unsigned char)0U);
        q1 = (uint8)vcmpmov(gt, pr1, n1, (uint8)(q1 - v_one), q1);
        vp = vp + v_step8;

        uint16 g16;
        g16.lo = (uint8)vshiftr(q0, (unsigned char)8U);
        g16.hi = (uint8)vshiftr(q1, (unsigned char)8U);
        *(ushort16 *)(gx_arr + x) = vcast(satu, g16);

        uint16 f16;
        f16.lo = q0 & v_255;
        f16.hi = q1 & v_255;
        ushort16 f_u16 = vcast(satu, f16);
        *(uchar16 *)(fx_arr + x) = vcast(satu, f_u16);
    }
#endif
    uint32_t p = (2U * x + 1U) * src_len;
    XM6_NO_VEC_UNROLL
    for (; x < dst_len; ++x) {
        uint32_t pc = (p < dst_len) ? dst_len : ((p > right_lim) ? right_lim : p);
        uint32_t n  = ((pc - dst_len) << 8) + dst_len;
        uint32_t q  = xm6_udiv32(n, den);
        gx_arr[x] = (uint16_t)(q >> 8);
        fx_arr[x] = (uint8_t)(q & 255U);
        p += 2U * src_len;
    }
}

/* 8-lane exact 32-bit VPU upsample coordinate map + pre-shifted gx_blk (byte offset!) + vectorized gx_rel */
static XM6_MINSIZE uint32_t still_build_upsample_map_q15(uint32_t dst_len, uint32_t src_len,
                                                          uint16_t * XM6_RESTRICT gx_arr,
                                                          int16_t  * XM6_RESTRICT fx15_arr,
                                                          uint16_t * XM6_RESTRICT gx_blk,
                                                          uint8_t  * XM6_RESTRICT gx_rel)
{
    uint32_t n_blk = dst_len >> 5;
    if (src_len <= 1U) {
        memset(gx_arr,   0, (size_t)dst_len * sizeof(uint16_t));
        memset(fx15_arr, 0, (size_t)dst_len * sizeof(int16_t));
        memset(gx_blk,   0, (size_t)n_blk * sizeof(uint16_t));
        memset(gx_rel,   0, (size_t)(n_blk << 5));
        return 1U;
    }

    uint32_t den       = 2U * dst_len;
    uint32_t right_lim = (2U * src_len - 1U) * dst_len;
    uint32_t inv_den   = xm6_rcp_u32_plus1(den);
    uint32_t x         = 0U;

#if defined(__cevaxm6__)
    const uint8 v_dst   = (uint8)dst_len;
    const uint8 v_rlim  = (uint8)right_lim;
    const uint8 v_step8 = (uint8)(16U * src_len);
    const uint8 v_one   = (uint8)1U;
    const uint8 v_255   = (uint8)255U;
    uint8 vp = vmpy(*(const uint8 *)xm6_cp_ptr()->ramp_odd8, src_len, (unsigned char)0U);

    for (; x + 16U <= dst_len; x += 16U) {
        uint8 pc0 = vmin(vmax(vp, v_dst), v_rlim);
        uint8 n0  = (uint8)vshiftl((uint8)(pc0 - v_dst), (char)8) + v_dst;
        uint8 q0  = vmpy(msb, n0, inv_den);
        uint8 pr0 = vmpy(q0, den, (unsigned char)0U);
        q0 = (uint8)vcmpmov(gt, pr0, n0, (uint8)(q0 - v_one), q0);
        vp = vp + v_step8;

        uint8 pc1 = vmin(vmax(vp, v_dst), v_rlim);
        uint8 n1  = (uint8)vshiftl((uint8)(pc1 - v_dst), (char)8) + v_dst;
        uint8 q1  = vmpy(msb, n1, inv_den);
        uint8 pr1 = vmpy(q1, den, (unsigned char)0U);
        q1 = (uint8)vcmpmov(gt, pr1, n1, (uint8)(q1 - v_one), q1);
        vp = vp + v_step8;

        uint16 g16;
        g16.lo = (uint8)vshiftr(q0, (unsigned char)8U);
        g16.hi = (uint8)vshiftr(q1, (unsigned char)8U);
        *(ushort16 *)(gx_arr + x) = vcast(satu, g16);

        uint16 f16;
        f16.lo = (uint8)vshiftl((uint8)(q0 & v_255), (char)7);
        f16.hi = (uint8)vshiftl((uint8)(q1 & v_255), (char)7);
        *(ushort16 *)(fx15_arr + x) = vcast(satu, f16);
    }
#endif
    uint32_t p = (2U * x + 1U) * src_len;
    XM6_NO_VEC_UNROLL
    for (; x < dst_len; ++x) {
        uint32_t pc = (p < dst_len) ? dst_len : ((p > right_lim) ? right_lim : p);
        uint32_t n  = ((pc - dst_len) << 8) + dst_len;
        uint32_t q  = xm6_udiv32(n, den);
        gx_arr[x]   = (uint16_t)(q >> 8);
        fx15_arr[x] = (int16_t)((q & 255U) << 7);
        p += 2U * src_len;
    }

    /* Build 32-px block-relative vperm indices (gx_blk pre-shifted to byte offset base << 1!) */
#if defined(__cevaxm6__)
    ushort16 max_v = (ushort16)0U;
    for (uint32_t blk = 0U; blk < n_blk; ++blk) {
        uint32_t x0   = blk << 5;
        uint16_t base = gx_arr[x0];
        gx_blk[blk]   = (uint16_t)(base << 1);
        ushort16 vb   = (ushort16)base;
        ushort16 d0   = *(const ushort16 *)(gx_arr + x0)       - vb;
        ushort16 d1   = *(const ushort16 *)(gx_arr + x0 + 16U) - vb;
        max_v = vmax(max_v, vmax(d0, d1));
        *(uchar32 *)(gx_rel + x0) = xm6_pack_u16_to_u8(d0, d1);
    }
    return (vcmp(gt, max_v, (unsigned short)14U) == 0U) ? 1U : 0U;
#else
    uint32_t max_span = 0U;
    for (uint32_t blk = 0U; blk < n_blk; ++blk) {
        uint32_t x0   = blk << 5;
        uint16_t base = gx_arr[x0];
        gx_blk[blk]   = (uint16_t)(base << 1);
        for (uint32_t k = 0U; k < 32U; ++k) {
            uint32_t d = (uint32_t)gx_arr[x0 + k] - (uint32_t)base;
            gx_rel[x0 + k] = (uint8_t)d;
            if (d > max_span) max_span = d;
        }
    }
    return (max_span <= 14U) ? 1U : 0U;
#endif
}

static XM6_MINSIZE void still_vcoord_map(uint32_t y, uint32_t dst_h, uint32_t src_h,
                             uint32_t *gy0, uint32_t *gy1, uint32_t *fy_q8)
{
    uint32_t p         = (2U * y + 1U) * src_h;
    uint32_t right_lim = (2U * src_h - 1U) * dst_h;
    if (src_h <= 1U || p <= dst_h) {
        *gy0 = 0U; *gy1 = 0U; *fy_q8 = 0U;
    } else if (p >= right_lim) {
        *gy0 = src_h - 1U; *gy1 = src_h - 1U; *fy_q8 = 0U;
    } else {
        uint32_t den = 2U * dst_h;
        uint32_t num = p - dst_h;
        uint32_t g   = xm6_udiv32(num, den);
        uint32_t rem = num - g * den;
        uint32_t fy  = xm6_udiv32(rem * 256U + dst_h, den);
        if (fy >= 256U) { g += 1U; fy = 0U; }
        if (g >= src_h - 1U) {
            *gy0 = src_h - 1U; *gy1 = src_h - 1U; *fy_q8 = 0U;
        } else {
            *gy0 = g; *gy1 = g + 1U; *fy_q8 = fy;
        }
    }
}

static XM6_NOINLINE void still_s1_extract_energy_row(const uint8_t * XM6_RESTRICT r_row,
                                                     const uint8_t * XM6_RESTRICT g_row,
                                                     const uint8_t * XM6_RESTRICT b_row,
                                                     uint16_t * XM6_RESTRICT lr_out,
                                                     uint16_t * XM6_RESTRICT lg_out,
                                                     uint16_t * XM6_RESTRICT lb_out,
                                                     uint32_t count,
                                                     uint32_t knee_q16,
                                                     uint16_t quad_inv_span,
                                                     uint32_t ev_gain_q8,
                                                     uint32_t src_q8,
                                                     uint32_t neu_q8,
                                                     uint16_t boost_quad_q14,
                                                     uint16_t boost_core_q14)
{
    uint32_t x = 0U;
#if defined(__cevaxm6__)
    const ushort16 v_knee = (ushort16)(uint16_t)knee_q16;
    const ushort16 v_ckn  = (ushort16)(uint16_t)HDF_CORE_KNEE_Q16;
    const uint8    v_bcap = (uint8)49151U;

    for (; x + 16U <= count; x += 16U) {
        uchar16 rv = *(const uchar16 *)(r_row + x);
        uchar16 gv = *(const uchar16 *)(g_row + x);
        uchar16 bv = *(const uchar16 *)(b_row + x);

        ushort16 lr = vpld(k_srgb_to_lin_u16, (short16)vcast(rv));
        ushort16 lg = vpld(k_srgb_to_lin_u16, (short16)vcast(gv));
        ushort16 lb = vpld(k_srgb_to_lin_u16, (short16)vcast(bv));

        ushort16 lmax = vmax(vmax(lr, lg), lb);
        uint16 lum_acc = vmpy(lr, (unsigned short)77U);
        lum_acc = vmac(lg, (unsigned short)150U, lum_acc);
        ushort16 llum = vmac(rnd, lb, (unsigned short)29U, (unsigned char)8U, lum_acc);
        ushort16 lpeak7 = vmpy(lmax, (unsigned short)7U, (unsigned char)3U);
        ushort16 ldrv = vmax(llum, lpeak7);

        ushort16 over  = vmax(ldrv, v_knee) - v_knee;
        ushort16 t     = vmpy(over, (unsigned short)quad_inv_span, (unsigned char)16U);
        ushort16 quad  = vmpy(t, t, (unsigned char)10U);
        ushort16 cover = vmax(ldrv, v_ckn) - v_ckn;
        ushort16 tc    = vmpy(cover, (unsigned short)5U, (unsigned char)6U);
        ushort16 core  = vmpy(tc, tc, (unsigned char)10U);

        uint16 raw = vmpy(quad, boost_quad_q14);
        raw = vmac(core, boost_core_q14, raw);

        uint8 r_lo = (uint8)vshiftr(raw.lo, (unsigned char)10U);
        uint8 r_hi = (uint8)vshiftr(raw.hi, (unsigned char)10U);
        uint8 b_lo = vmin(vmpy(rnd, r_lo, ev_gain_q8, (unsigned char)8U), v_bcap);
        uint8 b_hi = vmin(vmpy(rnd, r_hi, ev_gain_q8, (unsigned char)8U), v_bcap);
        uint16 b32; b32.lo = b_lo; b32.hi = b_hi;
        ushort16 boost = vcast(satu, b32);

        uint16 nt_acc = vmpy(ldrv, (unsigned short)neu_q8);
        ushort16 mr = vmac(rnd, lr, (unsigned short)src_q8, (unsigned char)8U, nt_acc);
        ushort16 mg = vmac(rnd, lg, (unsigned short)src_q8, (unsigned char)8U, nt_acc);
        ushort16 mb = vmac(rnd, lb, (unsigned short)src_q8, (unsigned char)8U, nt_acc);

        *(ushort16 *)(lr_out + x) = vaddsatus16(vmpy(rnd, lr, (unsigned short)1U, (unsigned char)2U),
                                                vmpy(rnd, boost, mr, (unsigned char)16U));
        *(ushort16 *)(lg_out + x) = vaddsatus16(vmpy(rnd, lg, (unsigned short)1U, (unsigned char)2U),
                                                vmpy(rnd, boost, mg, (unsigned char)16U));
        *(ushort16 *)(lb_out + x) = vaddsatus16(vmpy(rnd, lb, (unsigned short)1U, (unsigned char)2U),
                                                vmpy(rnd, boost, mb, (unsigned char)16U));
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; x < count; ++x) {
        uint32_t lr = k_srgb_to_lin_u16[r_row[x]];
        uint32_t lg = k_srgb_to_lin_u16[g_row[x]];
        uint32_t lb = k_srgb_to_lin_u16[b_row[x]];
        uint32_t lmax = (lr > lg) ? lr : lg;
        if (lb > lmax) lmax = lb;
        uint32_t llum   = (77U * lr + 150U * lg + 29U * lb + 128U) >> 8;
        uint32_t lpeak7 = (lmax * 7U) >> 3;
        uint32_t ldrv   = (llum >= lpeak7) ? llum : lpeak7;
        uint32_t over   = (ldrv > knee_q16) ? (ldrv - knee_q16) : 0U;
        uint32_t t      = (over * (uint32_t)quad_inv_span) >> 16;
        uint32_t quad   = (t * t) >> 10;
        uint32_t cover  = (ldrv > HDF_CORE_KNEE_Q16) ? (ldrv - HDF_CORE_KNEE_Q16) : 0U;
        uint32_t tc     = (cover * 5U) >> 6;
        uint32_t core   = (tc * tc) >> 10;
        uint32_t raw    = quad * boost_quad_q14 + core * boost_core_q14;
        uint32_t boost  = ((raw >> 10) * ev_gain_q8 + 128U) >> 8;
        if (boost > 49151U) boost = 49151U;
        uint32_t mr = (src_q8 * lr + neu_q8 * ldrv + 128U) >> 8;
        uint32_t mg = (src_q8 * lg + neu_q8 * ldrv + 128U) >> 8;
        uint32_t mb = (src_q8 * lb + neu_q8 * ldrv + 128U) >> 8;
        uint32_t er = ((lr + 2U) >> 2) + ((boost * mr + 32768U) >> 16);
        uint32_t eg = ((lg + 2U) >> 2) + ((boost * mg + 32768U) >> 16);
        uint32_t eb = ((lb + 2U) >> 2) + ((boost * mb + 32768U) >> 16);
        lr_out[x] = (uint16_t)((er > 65535U) ? 65535U : er);
        lg_out[x] = (uint16_t)((eg > 65535U) ? 65535U : eg);
        lb_out[x] = (uint16_t)((eb > 65535U) ? 65535U : eb);
    }
}

static XM6_NOINLINE void still_s1_ycc_to_rgb_strided(const uint8_t * XM6_RESTRICT yl,
                                                     const uint8_t * XM6_RESTRICT cl,
                                                     uint8_t * XM6_RESTRICT r_row,
                                                     uint8_t * XM6_RESTRICT g_row,
                                                     uint8_t * XM6_RESTRICT b_row,
                                                     uint32_t s1_sub_w, uint32_t s1_sh, uint32_t mono)
{
    if (mono) {
        XM6_NO_VEC_UNROLL
        for (uint32_t k = 0U; k < s1_sub_w; ++k) {
            uint8_t v = yl[k << s1_sh];
            r_row[k] = v; g_row[k] = v; b_row[k] = v;
        }
        return;
    }

    uint32_t k = 0U;
#if defined(__cevaxm6__)
    if (s1_sh == 2U) {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        const uchar32 p0 = *(const uchar32 *)cp->stride4_0;
        const uchar32 p1 = *(const uchar32 *)cp->stride4_1;
        for (; k + 16U <= s1_sub_w; k += 16U) {
            uint32_t off = k << 2;
            uchar32 y16  = (uchar32)vperm(*(const uchar32 *)(yl + off), *(const uchar32 *)(yl + off + 32U), p0);
            uchar32 ca   = *(const uchar32 *)(cl + off);
            uchar32 cb_b = *(const uchar32 *)(cl + off + 32U);
            uchar32 cb16 = (uchar32)vperm(ca, cb_b, p0);
            uchar32 cr16 = (uchar32)vperm(ca, cb_b, p1);

            short16 yv  = (short16)vcast(y16.lo);
            short16 cb  = (short16)vcast(cb16.lo) - (short16)128;
            short16 crv = (short16)vcast(cr16.lo) - (short16)128;
            short16 dr  = crv + xm6_sqrdmulh_s(crv, (short)(103 << 7));
            short16 db  = cb  + xm6_sqrdmulh_s(cb,  (short)(198 << 7));
            short16 dg  = -(xm6_sqrdmulh_s(cb, (short)(88 << 7)) + xm6_sqrdmulh_s(crv, (short)(183 << 7)));

            *(uchar16 *)(r_row + k) = vcast(satu, vclip((short16)(yv + dr), (short)0, (short)255));
            *(uchar16 *)(g_row + k) = vcast(satu, vclip((short16)(yv + dg), (short)0, (short)255));
            *(uchar16 *)(b_row + k) = vcast(satu, vclip((short16)(yv + db), (short)0, (short)255));
        }
    } else if (s1_sh == 1U) {
        XM6_NO_UNROLL
        for (; k + 16U <= s1_sub_w; k += 16U) {
            uint32_t off = k << 1;
            uchar32 y32 = *(const uchar32 *)(yl + off);
            uchar32 c32 = *(const uchar32 *)(cl + off);
            short16 yv  = (short16)vdeinterleave(y32);
            short16 cb  = (short16)vdeinterleave(c32) - (short16)128;
            short16 crv = (short16)vdeinterleave(odd, c32) - (short16)128;
            short16 dr  = crv + xm6_sqrdmulh_s(crv, (short)(103 << 7));
            short16 db  = cb  + xm6_sqrdmulh_s(cb,  (short)(198 << 7));
            short16 dg  = -(xm6_sqrdmulh_s(cb, (short)(88 << 7)) + xm6_sqrdmulh_s(crv, (short)(183 << 7)));

            *(uchar16 *)(r_row + k) = vcast(satu, vclip((short16)(yv + dr), (short)0, (short)255));
            *(uchar16 *)(g_row + k) = vcast(satu, vclip((short16)(yv + dg), (short)0, (short)255));
            *(uchar16 *)(b_row + k) = vcast(satu, vclip((short16)(yv + db), (short)0, (short)255));
        }
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; k < s1_sub_w; ++k) {
        uint32_t x = k << s1_sh;
        int16_t cb  = (int16_t)((int32_t)cl[x] - 128);
        int16_t crv = (int16_t)((int32_t)cl[x + 1U] - 128);
        int32_t dr  = (int32_t)crv + sqrdmulh_s16_fast(crv, (int16_t)(103 << 7));
        int32_t db  = (int32_t)cb  + sqrdmulh_s16_fast(cb,  (int16_t)(198 << 7));
        int32_t dg  = -(sqrdmulh_s16_fast(cb, (int16_t)(88 << 7)) +
                        sqrdmulh_s16_fast(crv, (int16_t)(183 << 7)));
        int32_t yv  = (int32_t)yl[x];
        r_row[k] = clamp_u8(yv + dr);
        g_row[k] = clamp_u8(yv + dg);
        b_row[k] = clamp_u8(yv + db);
    }
}

static XM6_NOINLINE void still_s1_ycc_to_rgb_full(const uint8_t * XM6_RESTRICT yl,
                                                  const uint8_t * XM6_RESTRICT cl,
                                                  uint8_t * XM6_RESTRICT r_row,
                                                  uint8_t * XM6_RESTRICT g_row,
                                                  uint8_t * XM6_RESTRICT b_row,
                                                  uint32_t width, uint32_t mono)
{
    if (mono) {
        xm6_vpu_memcpy(r_row, yl, width);
        xm6_vpu_memcpy(g_row, yl, width);
        xm6_vpu_memcpy(b_row, yl, width);
        return;
    }
    uint32_t x = 0U;
#if defined(__cevaxm6__)
    for (; x + 32U <= width; x += 32U) {
        uchar32 y32 = *(const uchar32 *)(yl + x);
        uchar32 c32 = *(const uchar32 *)(cl + x);
        short16 c   = (short16)vdeinterleave(c32) - (short16)128;
        short16 r   = (short16)vdeinterleave(odd, c32) - (short16)128;
        short16 y0  = (short16)vdeinterleave(y32);
        short16 y1  = (short16)vdeinterleave(odd, y32);

        short16 dr = vmpy(rnd, r, (short)HDF_RGB_R_CR, (unsigned char)8U);
        short16 db = vmpy(rnd, c, (short)HDF_RGB_B_CB, (unsigned char)8U);
        int16 g_acc = vmpy(c, (short)HDF_RGB_G_CB);
        short16 dg  = -vmac(rnd, r, (short)HDF_RGB_G_CR, (unsigned char)8U, g_acc);

        *(uchar32 *)(r_row + x) = xm6_clip_interleave_u8((short16)(y0 + dr), (short16)(y1 + dr));
        *(uchar32 *)(g_row + x) = xm6_clip_interleave_u8((short16)(y0 + dg), (short16)(y1 + dg));
        *(uchar32 *)(b_row + x) = xm6_clip_interleave_u8((short16)(y0 + db), (short16)(y1 + db));
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; x + 2U <= width; x += 2U) {
        int32_t c  = (int32_t)cl[x] - 128;
        int32_t r  = (int32_t)cl[x + 1U] - 128;
        int32_t dr = ashr_s32(HDF_RGB_R_CR * r + 128, 8);
        int32_t dg = -ashr_s32(HDF_RGB_G_CB * c + HDF_RGB_G_CR * r + 128, 8);
        int32_t db = ashr_s32(HDF_RGB_B_CB * c + 128, 8);
        int32_t y0 = (int32_t)yl[x], y1 = (int32_t)yl[x + 1U];
        r_row[x] = clamp_u8(y0 + dr); r_row[x + 1U] = clamp_u8(y1 + dr);
        g_row[x] = clamp_u8(y0 + dg); g_row[x + 1U] = clamp_u8(y1 + dg);
        b_row[x] = clamp_u8(y0 + db); b_row[x + 1U] = clamp_u8(y1 + db);
    }
}

static XM6_MINSIZE void still_downsample_2x2(const uint16_t * XM6_RESTRICT src, uint32_t sw, uint32_t sh, uint32_t ss,
                                              uint16_t * XM6_RESTRICT dst, uint32_t dw, uint32_t dh, uint32_t ds)
{
    for (uint32_t y = 0U; y < dh; ++y) {
        uint32_t y0 = 2U * y;
        uint32_t y1 = (y0 + 1U < sh) ? (y0 + 1U) : (sh - 1U);
        const uint16_t * XM6_RESTRICT r0 = src + (size_t)y0 * ss;
        const uint16_t * XM6_RESTRICT r1 = src + (size_t)y1 * ss;
        uint16_t * XM6_RESTRICT out = dst + (size_t)y * ds;
        uint32_t x = 0U;
#if defined(__cevaxm6__)
        uint32_t safe_dw = (sw >= 16U) ? (sw >> 1) : 0U;
        if (safe_dw > dw) safe_dw = dw;
        for (; x + 16U <= safe_dw; x += 16U) {
            uint8 s0a = vintrasum(sum2, *(const ushort16 *)(r0 + 2U * x))
                      + vintrasum(sum2, *(const ushort16 *)(r1 + 2U * x));
            uint8 s0b = vintrasum(sum2, *(const ushort16 *)(r0 + 2U * x + 16U))
                      + vintrasum(sum2, *(const ushort16 *)(r1 + 2U * x + 16U));
            uint16 q;
            q.lo = (uint8)vshiftr((uint8)(s0a + (uint8)2U), (unsigned char)2U);
            q.hi = (uint8)vshiftr((uint8)(s0b + (uint8)2U), (unsigned char)2U);
            *(ushort16 *)(out + x) = vcast(satu, q);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; x < dw; ++x) {
            uint32_t x0 = 2U * x;
            uint32_t x1 = (x0 + 1U < sw) ? (x0 + 1U) : (sw - 1U);
            uint32_t s  = (uint32_t)r0[x0] + r0[x1] + r1[x0] + r1[x1];
            out[x] = (uint16_t)((s + 2U) >> 2);
        }
        uint16_t last = out[dw - 1U];
        XM6_NO_VEC_UNROLL
        for (uint32_t p = dw; p < ds; ++p) out[p] = last;
    }
}

/* Fused single-pass Row-Major O(1) V-blur: saves unmodified cur_row inside the same vector loop! */
static XM6_MINSIZE void still_blur_v_row_major_o1(uint16_t * XM6_RESTRICT grid,
                                                   uint32_t * XM6_RESTRICT col_sum,
                                                   uint16_t ring[HDF_VBLUR_RING_SLOTS][HDF_GRID_MAX_STRIDE],
                                                   uint32_t w, uint32_t h, uint32_t stride,
                                                   uint32_t radius, uint32_t mul)
{
    uint32_t w16 = (w + 15U) & ~15U;
    if (w16 > stride) w16 = stride;

    memset(col_sum, 0, (size_t)w16 * sizeof(uint32_t));
    for (int32_t d = -(int32_t)radius; d <= (int32_t)radius; ++d) {
        uint32_t ry = (d < 0) ? 0U : (((uint32_t)d >= h) ? (h - 1U) : (uint32_t)d);
        const uint16_t * XM6_RESTRICT rptr = grid + (size_t)ry * stride;
        uint32_t x = 0U;
#if defined(__cevaxm6__)
        for (; x + 16U <= w; x += 16U) {
            ushort16 rv = *(const ushort16 *)(rptr + x);
            *(uint8 *)(col_sum + x)      = *(const uint8 *)(col_sum + x)      + (uint8)vcast(rv.lo);
            *(uint8 *)(col_sum + x + 8U) = *(const uint8 *)(col_sum + x + 8U) + (uint8)vcast(rv.hi);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; x < w; ++x) col_sum[x] += rptr[x];
    }

    {
        uint16_t * XM6_RESTRICT r0_save = ring[0];
        uint32_t x = 0U;
#if defined(__cevaxm6__)
        const uint8 vr = (uint8)radius;
        for (; x + 16U <= w; x += 16U) {
            *(ushort16 *)(r0_save + x) = *(const ushort16 *)(grid + x);
            uint16 q;
            q.lo = vmpy(msb, (uint8)(*(const uint8 *)(col_sum + x)      + vr), mul);
            q.hi = vmpy(msb, (uint8)(*(const uint8 *)(col_sum + x + 8U) + vr), mul);
            *(ushort16 *)(grid + x) = vcast(satu, q);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; x < w; ++x) {
            r0_save[x] = grid[x];
            grid[x]    = (uint16_t)(((uint64_t)(col_sum[x] + radius) * mul) >> 32);
        }
    }

    for (uint32_t y = 1U; y < h; ++y) {
        int32_t li = (int32_t)y - 1 - (int32_t)radius;
        int32_t ei = (int32_t)y + (int32_t)radius;
        uint32_t y_leave = (li < 0) ? 0U : (uint32_t)li;
        uint32_t y_enter = ((uint32_t)ei >= h) ? (h - 1U) : (uint32_t)ei;

        const uint16_t * XM6_RESTRICT leave_row = ring[y_leave & (HDF_VBLUR_RING_SLOTS - 1U)];
        const uint16_t * XM6_RESTRICT enter_row = grid + (size_t)y_enter * stride;
        uint16_t * XM6_RESTRICT cur_row         = grid + (size_t)y * stride;
        uint16_t * XM6_RESTRICT save_slot       = ring[y & (HDF_VBLUR_RING_SLOTS - 1U)];

        uint32_t x = 0U;
#if defined(__cevaxm6__)
        const uint8 vr = (uint8)radius;
        for (; x + 16U <= w; x += 16U) {
            ushort16 en  = *(const ushort16 *)(enter_row + x);
            ushort16 lv  = *(const ushort16 *)(leave_row + x);
            ushort16 cur = *(const ushort16 *)(cur_row   + x);
            *(ushort16 *)(save_slot + x) = cur;
            uint8 s0 = *(const uint8 *)(col_sum + x)      + (uint8)vcast(en.lo) - (uint8)vcast(lv.lo);
            uint8 s1 = *(const uint8 *)(col_sum + x + 8U) + (uint8)vcast(en.hi) - (uint8)vcast(lv.hi);
            *(uint8 *)(col_sum + x)      = s0;
            *(uint8 *)(col_sum + x + 8U) = s1;
            uint16 q;
            q.lo = vmpy(msb, (uint8)(s0 + vr), mul);
            q.hi = vmpy(msb, (uint8)(s1 + vr), mul);
            *(ushort16 *)(cur_row + x) = vcast(satu, q);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; x < w; ++x) {
            uint16_t en  = enter_row[x];
            uint16_t lv  = leave_row[x];
            save_slot[x] = cur_row[x];
            uint32_t s   = col_sum[x] + (uint32_t)en - (uint32_t)lv;
            col_sum[x]   = s;
            cur_row[x]   = (uint16_t)(((uint64_t)(s + radius) * mul) >> 32);
        }
    }
}

/* 8-lane Hillis-Steele Vector Prefix-Sum H-blur leaf (zero vector spills across V-blur!) */
static XM6_MINSIZE void still_blur_h_row_major(uint16_t * XM6_RESTRICT grid,
                                                uint32_t * XM6_RESTRICT h_sum,
                                                uint32_t w, uint32_t h, uint32_t stride,
                                                uint32_t radius, uint32_t mul)
{
#if defined(__cevaxm6__)
    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 shl4   = *(const uchar32 *)cp->shl4;
    const uchar32 shl8   = *(const uchar32 *)cp->shl8;
    const uchar32 shl16  = *(const uchar32 *)cp->shl16;
    const uchar32 bcast7 = *(const uchar32 *)cp->bcast7;
    const uchar32 zero_v = (uchar32)0U;
    const uint8   vr     = (uint8)radius;
#endif
    /* p = h_sum + 15U -> p[-15..-1] left pad, p[1] = h_sum[16] is 64B aligned! */
    int32_t * XM6_RESTRICT p = (int32_t *)h_sum + 15U;

    for (uint32_t y = 0U; y < h; ++y) {
        uint16_t * XM6_RESTRICT row = grid + (size_t)y * stride;
        p[0] = 0;
        uint32_t x = 0U;
#if defined(__cevaxm6__)
        uint8 carry = (uint8)0U;
        for (; x + 8U <= w; x += 8U) {
            uint8 v   = (uint8)vcast(*(const ushort8 *)(row + x));
            uint8 s1  = v  + (uint8)vperm(zero_v, (uchar32)v,  shl4);
            uint8 s2  = s1 + (uint8)vperm(zero_v, (uchar32)s1, shl8);
            uint8 s3  = s2 + (uint8)vperm(zero_v, (uchar32)s2, shl16);
            uint8 out = s3 + carry;
            *(uint8 *)(p + 1U + x) = out;
            carry = (uint8)vperm((uchar32)out, (uchar32)out, bcast7);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; x < w; ++x) {
            p[x + 1U] = p[x] + (int32_t)row[x];
        }
        int32_t r0 = (int32_t)row[0];
        int32_t rl = (int32_t)row[w - 1U];
        int32_t pw = p[w];
        XM6_NO_VEC_UNROLL
        for (uint32_t k = 1U; k <= radius; ++k) {
            p[-(int32_t)k] = -(int32_t)(k * (uint32_t)r0);
            p[w + k]       = pw + (int32_t)(k * (uint32_t)rl);
        }

        x = 0U;
#if defined(__cevaxm6__)
        const int32_t * XM6_RESTRICT pa = p + radius + 1U;
        const int32_t * XM6_RESTRICT ps = p - (int32_t)radius;
        for (; x + 16U <= w; x += 16U) {
            uint8 s0 = (uint8)(*(const int8 *)(pa + x)      - *(const int8 *)(ps + x))      + vr;
            uint8 s1 = (uint8)(*(const int8 *)(pa + x + 8U) - *(const int8 *)(ps + x + 8U)) + vr;
            uint16 q;
            q.lo = vmpy(msb, s0, mul);
            q.hi = vmpy(msb, s1, mul);
            *(ushort16 *)(row + x) = vcast(satu, q);
        }
#endif
        XM6_NO_VEC_UNROLL
        for (; x < w; ++x) {
            uint32_t s = (uint32_t)(p[x + radius + 1U] - p[(int32_t)x - (int32_t)radius]) + radius;
            row[x] = (uint16_t)(((uint64_t)s * mul) >> 32);
        }
        uint16_t last = row[w - 1U];
        XM6_NO_VEC_UNROLL
        for (uint32_t pad = w; pad < stride; ++pad) row[pad] = last;
    }
}

/* 3-pass orchestrator (tiny stack frame, calls leaf H-blur & V-blur sequentially) */
static XM6_MINSIZE void still_blur_grid_3pass(uint16_t * XM6_RESTRICT grid,
                                              uint32_t * XM6_RESTRICT h_sum,
                                              uint32_t * XM6_RESTRICT v_sum,
                                              uint16_t v_ring[HDF_VBLUR_RING_SLOTS][HDF_GRID_MAX_STRIDE],
                                              uint32_t w, uint32_t h, uint32_t stride, uint32_t radius)
{
    if (!radius || (w <= 1U && h <= 1U)) return;
    uint32_t mul = xm6_rcp_u32_plus1(2U * radius + 1U);
    for (uint32_t pass = 0U; pass < 3U; ++pass) {
        if (w > 1U) {
            still_blur_h_row_major(grid, h_sum, w, h, stride, radius, mul);
        }
        if (h > 1U) {
            still_blur_v_row_major_o1(grid, v_sum, v_ring, w, h, stride, radius, mul);
        }
    }
}

static XM6_MINSIZE uint32_t still_vlerp_row(const uint16_t * XM6_RESTRICT r0,
                                             const uint16_t * XM6_RESTRICT r1,
                                             uint16_t * XM6_RESTRICT out,
                                             uint32_t gw, uint32_t fy_q8, uint32_t pad_tail)
{
    uint32_t w0 = 256U - fy_q8;
    uint32_t x = 0U;
    uint32_t nz = 0U;
#if defined(__cevaxm6__)
    ushort16 or_v = (ushort16)0U;
    for (; x + 16U <= gw; x += 16U) {
        uint16 acc = vmpy(*(const ushort16 *)(r0 + x), (unsigned short)w0);
        ushort16 ov = vmac(rnd, *(const ushort16 *)(r1 + x), (unsigned short)fy_q8, (unsigned char)8U, acc);
        *(ushort16 *)(out + x) = ov;
        or_v = or_v | ov;
    }
    if (vcmp(neq, or_v, (unsigned short)0U) != 0U) nz = 1U;
#endif
    XM6_NO_VEC_UNROLL
    for (; x < gw; ++x) {
        uint16_t v = (uint16_t)((w0 * r0[x] + fy_q8 * r1[x] + 128U) >> 8);
        out[x] = v;
        if (v) nz = 1U;
    }
    uint16_t last = gw ? out[gw - 1U] : 0U;
    uint32_t p = 0U;
#if defined(__cevaxm6__)
    ushort16 vlast = (ushort16)last;
    for (; p + 16U <= pad_tail; p += 16U) {
        *(ushort16 *)(out + gw + p) = vlast;
    }
    if (p + 8U <= pad_tail) {
        *(ushort8 *)(out + gw + p) = vlast.lo;
        p += 8U;
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; p < pad_tail; ++p) out[gw + p] = last;
    return nz;
}

static XM6_MINSIZE void still_hlerp_row(const uint16_t * XM6_RESTRICT vrow,
                                         const uint16_t * XM6_RESTRICT gx,
                                         const uint8_t * XM6_RESTRICT fx,
                                         uint16_t * XM6_RESTRICT out, uint32_t w)
{
    uint32_t x = 0U;
#if defined(__cevaxm6__)
    for (; x + 16U <= w; x += 16U) {
        short16 g  = *(const short16 *)(gx + x);
        short16 g1 = g + (short16)1;
        ushort16 f = vcast(*(const uchar16 *)(fx + x));
        ushort16 w0 = (ushort16)256U - f;
        /* XM6 ISA Vol II Sec 6.7 Restriction 2: .ds2 requires 4B-aligned addresses,
         * which odd gx[x] violates on real silicon (v1 reads 0). Use two legal 2B .ds gathers. */
        ushort16 v0 = vpld(vrow, g);
        ushort16 v1 = vpld(vrow, g1);
        uint16 acc = vmpy(v0, w0);
        *(ushort16 *)(out + x) = vmac(rnd, v1, f, (unsigned char)8U, acc);
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; x < w; ++x) {
        uint32_t g = gx[x], f = fx[x];
        out[x] = (uint16_t)(((256U - f) * vrow[g] + f * vrow[g + 1U] + 128U) >> 8);
    }
}

typedef struct {
    uint16_t gw, gh, gws;
    uint16_t gw1, gh1, gws1;
    uint16_t gw2, gh2, gws2;
    uint16_t r1, r2, r3;
    uint16_t w1, w2, w3;
    uint16_t k_q12;
} StillPyrCfg;

static XM6_MINSIZE void still_s2_blend_row(uint16_t * XM6_RESTRICT row0,
                                            const uint16_t * XM6_RESTRICT s2r,
                                            const uint16_t * XM6_RESTRICT s3r,
                                            const StillPyrCfg *cfg,
                                            uint32_t white_scale_q8)
{
    uint32_t gw = cfg->gw, gws = cfg->gws;
    uint32_t w1 = cfg->w1, w2 = cfg->w2, w3 = cfg->w3, k_q12 = cfg->k_q12;
    uint32_t x = 0U;
#if defined(__cevaxm6__)
    if (white_scale_q8 == 256U) {
        for (; x + 16U <= gw; x += 16U) {
            uint16 acc = vmpy(*(const ushort16 *)(row0 + x), (unsigned short)w1);
            acc = vmac(*(const ushort16 *)(s2r + x), (unsigned short)w2, acc);
            ushort16 mix = vmac(rnd, *(const ushort16 *)(s3r + x), (unsigned short)w3, (unsigned char)8U, acc);
            *(ushort16 *)(row0 + x) = vmpy(rnd, mix, (unsigned short)k_q12, (unsigned char)11U);
        }
    } else {
        XM6_NO_UNROLL
        for (; x + 16U <= gw; x += 16U) {
            uint16 acc = vmpy(*(const ushort16 *)(row0 + x), (unsigned short)w1);
            acc = vmac(*(const ushort16 *)(s2r + x), (unsigned short)w2, acc);
            ushort16 mix = vmac(rnd, *(const ushort16 *)(s3r + x), (unsigned short)w3, (unsigned char)8U, acc);
            uint16 wacc = vmpy(mix, (unsigned short)white_scale_q8);
            uint16 wsh;
            wsh.lo = (uint8)vshiftr((uint8)(wacc.lo + (uint8)128U), (unsigned char)8U);
            wsh.hi = (uint8)vshiftr((uint8)(wacc.hi + (uint8)128U), (unsigned char)8U);
            mix = vcast(satu, wsh);
            *(ushort16 *)(row0 + x) = vmpy(rnd, mix, (unsigned short)k_q12, (unsigned char)11U);
        }
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; x < gw; ++x) {
        uint32_t mix = (w1 * row0[x] + w2 * s2r[x] + w3 * s3r[x] + 128U) >> 8;
        if (white_scale_q8 != 256U) mix = (mix * white_scale_q8 + 128U) >> 8;
        if (mix > 65535U) mix = 65535U;
        row0[x] = (uint16_t)((mix * k_q12 + 1024U) >> 11);
    }
    uint16_t last = row0[gw - 1U];
    XM6_NO_VEC_UNROLL
    for (uint32_t p = gw; p < gws; ++p) row0[p] = last;
}

static XM6_MINSIZE void still_build_channel_pyramid_idm(Xm6StillV2IdmWs *idm, uint16_t *ext_grid,
                                                        const StillPyrCfg *cfg,
                                                        uint32_t white_scale_q8,
                                                        const HdfDmaCtx *dma)
{
    uint32_t gw = cfg->gw, gh = cfg->gh, gws = cfg->gws;
    uint32_t gw1 = cfg->gw1, gh1 = cfg->gh1, gws1 = cfg->gws1;
    uint32_t gw2 = cfg->gw2, gh2 = cfg->gh2, gws2 = cfg->gws2;
    uint32_t g0_bytes = gws * gh * 2U;
    hdf_dma_1d_r(dma, idm->s2.grid_ch, (uint64_t)(uintptr_t)ext_grid, g0_bytes);

    still_downsample_2x2(idm->s2.grid_ch, gw, gh, gws, idm->s2.lvl1, gw1, gh1, gws1);
    still_downsample_2x2(idm->s2.lvl1, gw1, gh1, gws1, idm->s2.lvl2, gw2, gh2, gws2);

    still_blur_grid_3pass(idm->s2.grid_ch, idm->s2.work.blur.hblur_sum,
                          idm->s2.work.blur.vblur_sum, idm->s2.work.blur.vblur_ring,
                          gw, gh, gws, cfg->r1);
    still_blur_grid_3pass(idm->s2.lvl1, idm->s2.work.blur.hblur_sum,
                          idm->s2.work.blur.vblur_sum, idm->s2.work.blur.vblur_ring,
                          gw1, gh1, gws1, cfg->r2);
    still_blur_grid_3pass(idm->s2.lvl2, idm->s2.work.blur.hblur_sum,
                          idm->s2.work.blur.vblur_sum, idm->s2.work.blur.vblur_ring,
                          gw2, gh2, gws2, cfg->r3);

    still_build_upsample_map_u8(gw, gw1, idm->s2.work.blend.gx1, idm->s2.work.blend.fx1);
    still_build_upsample_map_u8(gw, gw2, idm->s2.work.blend.gx2, idm->s2.work.blend.fx2);

    for (uint32_t y = 0U; y < gh; ++y) {
        uint32_t y1_0, y1_1, fy1, y2_0, y2_1, fy2;
        still_vcoord_map(y, gh, gh1, &y1_0, &y1_1, &fy1);
        still_vcoord_map(y, gh, gh2, &y2_0, &y2_1, &fy2);

        still_vlerp_row(idm->s2.lvl1 + (size_t)y1_0 * gws1,
                        idm->s2.lvl1 + (size_t)y1_1 * gws1,
                        idm->s2.work.blend.vrow1, gw1, fy1, HDF_VROW_PAD);
        still_vlerp_row(idm->s2.lvl2 + (size_t)y2_0 * gws2,
                        idm->s2.lvl2 + (size_t)y2_1 * gws2,
                        idm->s2.work.blend.vrow2, gw2, fy2, HDF_VROW_PAD);
        still_hlerp_row(idm->s2.work.blend.vrow1,
                        idm->s2.work.blend.gx1, idm->s2.work.blend.fx1,
                        idm->s2.work.blend.s2_row, gw);
        still_hlerp_row(idm->s2.work.blend.vrow2,
                        idm->s2.work.blend.gx2, idm->s2.work.blend.fx2,
                        idm->s2.work.blend.s3_row, gw);

        still_s2_blend_row(idm->s2.grid_ch + (size_t)y * gws,
                           idm->s2.work.blend.s2_row,
                           idm->s2.work.blend.s3_row,
                           cfg, white_scale_q8);
    }

    hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)ext_grid, idm->s2.grid_ch, g0_bytes);
}

/* ============================================================================
 * STILL Stage 3 HOT KERNELS — ZERO-vpld Linear vld+vperm + Software-Pipelined SIMD
 * ============================================================================ */

/* Fast exact row-black check for Stage 1 skip (Y==0 && C==128 => R=G=B=0 => er=eg=eb=0!) */
static XM6_MINSIZE uint32_t still_row_is_exact_zero(const uint8_t * XM6_RESTRICT y_row,
                                                     const uint8_t * XM6_RESTRICT c_row,
                                                     uint32_t width, uint32_t mono)
{
    uint32_t i = 0U;
#if defined(__cevaxm6__)
    uchar32 y_or = (uchar32)0U;
    if (mono) {
        for (; i + 32U <= width; i += 32U) {
            y_or = y_or | *(const uchar32 *)(y_row + i);
        }
        if (vcmp(neq, y_or, (unsigned char)0U) != 0U) return 0U;
    } else {
        uchar32 c_xor = (uchar32)0U;
        const uchar32 v128 = (uchar32)128U;
        for (; i + 32U <= width; i += 32U) {
            y_or  = y_or  | *(const uchar32 *)(y_row + i);
            c_xor = c_xor | (*(const uchar32 *)(c_row + i) ^ v128);
        }
        if (vcmp(neq, (uchar32)(y_or | c_xor), (unsigned char)0U) != 0U) return 0U;
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; i < width; ++i) {
        if (y_row[i] != 0U) return 0U;
        if (!mono && c_row[i] != 128U) return 0U;
    }
    return 1U;
}

static XM6_NOINLINE uint32_t still_tile_hlerp_q15(Xm6StillV2IdmWs *idm, uint32_t x_off,
                                                  uint32_t tn, uint32_t mono, uint32_t use_vperm)
{
    const uint16_t * XM6_RESTRICT vr       = idm->s3.vrow_r;
    const uint16_t * XM6_RESTRICT vg       = idm->s3.vrow_g;
    const uint16_t * XM6_RESTRICT vb       = idm->s3.vrow_b;
    const uint16_t * XM6_RESTRICT gx       = idm->s3.gx_arr + x_off;
    const int16_t  * XM6_RESTRICT fx15_arr = idm->s3.fx15_arr + x_off;
    const uint16_t * XM6_RESTRICT gx_blk   = idm->s3.gx_blk + (x_off >> 5);
    const uint8_t  * XM6_RESTRICT gx_rel   = idm->s3.gx_rel + x_off;
    uint16_t * XM6_RESTRICT sr             = idm->s3.tile_s[0];
    uint16_t * XM6_RESTRICT sg             = idm->s3.tile_s[1];
    uint16_t * XM6_RESTRICT sb             = idm->s3.tile_s[2];
    uint32_t i = 0U;
    uint16_t sor = 0U;
#if defined(__cevaxm6__)
    ushort16 sor_v = (ushort16)0U;
    if (__builtin_expect(use_vperm != 0U, 1)) {
        /* ZERO-vpld Linear vld + vperm path (32 px/iter x2 -> ZERO bank-conflict stalls!) */
        const uchar32 rot16 = *(const uchar32 *)xm6_cp_ptr()->rot16;
        const uchar32 v_one = (uchar32)1U;
        if (mono) {
            _Pragma("clang loop unroll(disable)")
            for (; i + 64U <= tn; i += 64U) {
                uint32_t b0   = gx_blk[i >> 5];
                uint32_t b1   = gx_blk[(i >> 5) + 1U];
                uchar32  da0  = *(const uchar32 *)(gx_rel + i);
                uchar32  db0  = *(const uchar32 *)(gx_rel + i + 32U);
                short16  fa0  = *(const short16 *)(fx15_arr + i);
                short16  fa1  = *(const short16 *)(fx15_arr + i + 16U);
                short16  fb0  = *(const short16 *)(fx15_arr + i + 32U);
                short16  fb1  = *(const short16 *)(fx15_arr + i + 48U);
                uchar32  da1  = (uchar32)vperm(da0, da0, rot16);
                uchar32  db1  = (uchar32)vperm(db0, db0, rot16);
                uchar32  da0p = da0 + v_one, da1p = da1 + v_one;
                uchar32  db0p = db0 + v_one, db1p = db1 + v_one;
                ushort16 wra  = *(const ushort16 *)((const uint8_t *)vr + b0);
                ushort16 wrb  = *(const ushort16 *)((const uint8_t *)vr + b1);
                ushort16 ra0  = xm6_lerp_q15((ushort16)vperm(wra, wra, da0), (ushort16)vperm(wra, wra, da0p), fa0);
                ushort16 ra1  = xm6_lerp_q15((ushort16)vperm(wra, wra, da1), (ushort16)vperm(wra, wra, da1p), fa1);
                ushort16 rb0  = xm6_lerp_q15((ushort16)vperm(wrb, wrb, db0), (ushort16)vperm(wrb, wrb, db0p), fb0);
                ushort16 rb1  = xm6_lerp_q15((ushort16)vperm(wrb, wrb, db1), (ushort16)vperm(wrb, wrb, db1p), fb1);
                *(ushort16 *)(sr + i)       = ra0; *(ushort16 *)(sr + i + 16U) = ra1;
                *(ushort16 *)(sr + i + 32U) = rb0; *(ushort16 *)(sr + i + 48U) = rb1;
                sor_v = sor_v | ra0 | ra1 | rb0 | rb1;
            }
            if (i + 32U <= tn) {
                uint32_t base = gx_blk[i >> 5];
                uchar32  d0   = *(const uchar32 *)(gx_rel + i);
                uchar32  d1   = (uchar32)vperm(d0, d0, rot16);
                ushort16 wr   = *(const ushort16 *)((const uint8_t *)vr + base);
                ushort16 r0   = xm6_lerp_q15((ushort16)vperm(wr, wr, d0), (ushort16)vperm(wr, wr, (uchar32)(d0 + v_one)), *(const short16 *)(fx15_arr + i));
                ushort16 r1   = xm6_lerp_q15((ushort16)vperm(wr, wr, d1), (ushort16)vperm(wr, wr, (uchar32)(d1 + v_one)), *(const short16 *)(fx15_arr + i + 16U));
                *(ushort16 *)(sr + i) = r0; *(ushort16 *)(sr + i + 16U) = r1;
                sor_v = sor_v | r0 | r1;
                i += 32U;
            }
        } else {
            /* True 64-px single-block loop: ZERO mid-loop branch, 3-VPU + 3-Bank saturated! */
            _Pragma("clang loop unroll(disable)")
            for (; i + 64U <= tn; i += 64U) {
                uint32_t b0   = gx_blk[i >> 5];
                uint32_t b1   = gx_blk[(i >> 5) + 1U];
                uchar32  da0  = *(const uchar32 *)(gx_rel + i);
                uchar32  db0  = *(const uchar32 *)(gx_rel + i + 32U);
                short16  fa0  = *(const short16 *)(fx15_arr + i);
                short16  fa1  = *(const short16 *)(fx15_arr + i + 16U);
                short16  fb0  = *(const short16 *)(fx15_arr + i + 32U);
                short16  fb1  = *(const short16 *)(fx15_arr + i + 48U);

                uchar32  da1  = (uchar32)vperm(da0, da0, rot16);
                uchar32  db1  = (uchar32)vperm(db0, db0, rot16);
                uchar32  da0p = da0 + v_one, da1p = da1 + v_one;
                uchar32  db0p = db0 + v_one, db1p = db1 + v_one;

                ushort16 wra  = *(const ushort16 *)((const uint8_t *)vr + b0), wrb = *(const ushort16 *)((const uint8_t *)vr + b1);
                ushort16 wga  = *(const ushort16 *)((const uint8_t *)vg + b0), wgb = *(const ushort16 *)((const uint8_t *)vg + b1);
                ushort16 wba  = *(const ushort16 *)((const uint8_t *)vb + b0), wbb = *(const ushort16 *)((const uint8_t *)vb + b1);

                ushort16 ra0  = xm6_lerp_q15((ushort16)vperm(wra, wra, da0), (ushort16)vperm(wra, wra, da0p), fa0);
                ushort16 ra1  = xm6_lerp_q15((ushort16)vperm(wra, wra, da1), (ushort16)vperm(wra, wra, da1p), fa1);
                ushort16 rb0  = xm6_lerp_q15((ushort16)vperm(wrb, wrb, db0), (ushort16)vperm(wrb, wrb, db0p), fb0);
                ushort16 rb1  = xm6_lerp_q15((ushort16)vperm(wrb, wrb, db1), (ushort16)vperm(wrb, wrb, db1p), fb1);

                ushort16 ga0  = xm6_lerp_q15((ushort16)vperm(wga, wga, da0), (ushort16)vperm(wga, wga, da0p), fa0);
                ushort16 ga1  = xm6_lerp_q15((ushort16)vperm(wga, wga, da1), (ushort16)vperm(wga, wga, da1p), fa1);
                ushort16 gb0  = xm6_lerp_q15((ushort16)vperm(wgb, wgb, db0), (ushort16)vperm(wgb, wgb, db0p), fb0);
                ushort16 gb1  = xm6_lerp_q15((ushort16)vperm(wgb, wgb, db1), (ushort16)vperm(wgb, wgb, db1p), fb1);

                ushort16 ba0  = xm6_lerp_q15((ushort16)vperm(wba, wba, da0), (ushort16)vperm(wba, wba, da0p), fa0);
                ushort16 ba1  = xm6_lerp_q15((ushort16)vperm(wba, wba, da1), (ushort16)vperm(wba, wba, da1p), fa1);
                ushort16 bb0  = xm6_lerp_q15((ushort16)vperm(wbb, wbb, db0), (ushort16)vperm(wbb, wbb, db0p), fb0);
                ushort16 bb1  = xm6_lerp_q15((ushort16)vperm(wbb, wbb, db1), (ushort16)vperm(wbb, wbb, db1p), fb1);

                *(ushort16 *)(sr + i)       = ra0; *(ushort16 *)(sr + i + 16U) = ra1;
                *(ushort16 *)(sr + i + 32U) = rb0; *(ushort16 *)(sr + i + 48U) = rb1;
                *(ushort16 *)(sg + i)       = ga0; *(ushort16 *)(sg + i + 16U) = ga1;
                *(ushort16 *)(sg + i + 32U) = gb0; *(ushort16 *)(sg + i + 48U) = gb1;
                *(ushort16 *)(sb + i)       = ba0; *(ushort16 *)(sb + i + 16U) = ba1;
                *(ushort16 *)(sb + i + 32U) = bb0; *(ushort16 *)(sb + i + 48U) = bb1;
                sor_v = sor_v | ra0 | ra1 | rb0 | rb1 | ga0 | ga1 | gb0 | gb1 | ba0 | ba1 | bb0 | bb1;
            }
            if (i + 32U <= tn) {
                uint32_t base = gx_blk[i >> 5];
                uchar32  d0   = *(const uchar32 *)(gx_rel + i);
                uchar32  d1   = (uchar32)vperm(d0, d0, rot16);
                uchar32  d0p1 = d0 + v_one, d1p1 = d1 + v_one;
                short16  f0   = *(const short16 *)(fx15_arr + i);
                short16  f1   = *(const short16 *)(fx15_arr + i + 16U);
                ushort16 wr   = *(const ushort16 *)((const uint8_t *)vr + base);
                ushort16 wg   = *(const ushort16 *)((const uint8_t *)vg + base);
                ushort16 wb   = *(const ushort16 *)((const uint8_t *)vb + base);
                ushort16 r0   = xm6_lerp_q15((ushort16)vperm(wr, wr, d0), (ushort16)vperm(wr, wr, d0p1), f0);
                ushort16 r1   = xm6_lerp_q15((ushort16)vperm(wr, wr, d1), (ushort16)vperm(wr, wr, d1p1), f1);
                ushort16 g0   = xm6_lerp_q15((ushort16)vperm(wg, wg, d0), (ushort16)vperm(wg, wg, d0p1), f0);
                ushort16 g1   = xm6_lerp_q15((ushort16)vperm(wg, wg, d1), (ushort16)vperm(wg, wg, d1p1), f1);
                ushort16 b0   = xm6_lerp_q15((ushort16)vperm(wb, wb, d0), (ushort16)vperm(wb, wb, d0p1), f0);
                ushort16 b1   = xm6_lerp_q15((ushort16)vperm(wb, wb, d1), (ushort16)vperm(wb, wb, d1p1), f1);
                *(ushort16 *)(sr + i) = r0; *(ushort16 *)(sr + i + 16U) = r1;
                *(ushort16 *)(sg + i) = g0; *(ushort16 *)(sg + i + 16U) = g1;
                *(ushort16 *)(sb + i) = b0; *(ushort16 *)(sb + i + 16U) = b1;
                sor_v = sor_v | r0 | r1 | g0 | g1 | b0 | b1;
                i += 32U;
            }
        }
    }
    if (vcmp(neq, sor_v, (unsigned short)0U) != 0U) sor = 1U;
#endif
    XM6_NO_VEC_UNROLL
    for (; i < tn; ++i) {
        uint32_t g   = gx[i];
        int16_t fx15 = fx15_arr[i];
        int16_t ar   = (int16_t)vr[g], br = (int16_t)vr[g + 1U];
        uint16_t rv  = (uint16_t)(int16_t)(ar + sqrdmulh_s16_fast((int16_t)(br - ar), fx15));
        sr[i] = rv;
        sor  |= rv;
        if (!mono) {
            int16_t ag = (int16_t)vg[g], bg = (int16_t)vg[g + 1U];
            int16_t ab = (int16_t)vb[g], bb = (int16_t)vb[g + 1U];
            uint16_t gv = (uint16_t)(int16_t)(ag + sqrdmulh_s16_fast((int16_t)(bg - ag), fx15));
            uint16_t bv = (uint16_t)(int16_t)(ab + sqrdmulh_s16_fast((int16_t)(bb - ab), fx15));
            sg[i] = gv;
            sb[i] = bv;
            sor  |= (uint16_t)(gv | bv);
        }
    }
    return (sor != 0U) ? 1U : 0U;
}

static XM6_NOINLINE uint32_t still_tile_is_black(const uint8_t * XM6_RESTRICT y_row,
                                                 const uint8_t * XM6_RESTRICT c_row,
                                                 uint32_t tn, uint32_t mono)
{
    uint32_t i = 0U;
    uint32_t ym = 0U, cm = 0U;
#if defined(__cevaxm6__)
    uchar32 ym_v = (uchar32)0U;
    uchar32 cm_v = (uchar32)0U;
    if (mono) {
        XM6_NO_UNROLL
        for (; i + 32U <= tn; i += 32U) {
            ym_v = vmax(ym_v, *(const uchar32 *)(y_row + i));
        }
        if (vcmp(gt, ym_v, (unsigned char)2U) != 0U) return 0U;
    } else {
        XM6_NO_UNROLL
        for (; i + 32U <= tn; i += 32U) {
            ym_v = vmax(ym_v, *(const uchar32 *)(y_row + i));
            cm_v = vmax(cm_v, vabssub(*(const uchar32 *)(c_row + i), (unsigned char)128U));
        }
        uint32_t y_gt2 = vcmp(gt, ym_v, (unsigned char)2U);
        uint32_t y_gt0 = vcmp(gt, ym_v, (unsigned char)0U);
        uint32_t c_gt1 = vcmp(gt, cm_v, (unsigned char)1U);
        uint32_t c_gt0 = vcmp(gt, cm_v, (unsigned char)0U);
        if (!((y_gt2 == 0U && c_gt0 == 0U) || (y_gt0 == 0U && c_gt1 == 0U))) return 0U;
        if (y_gt0 != 0U) ym = 1U;
        if (c_gt0 != 0U) cm = 1U;
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; i < tn; ++i) {
        uint32_t yv = y_row[i];
        if (yv > ym) ym = yv;
        if (!mono) {
            uint32_t cv = c_row[i];
            uint32_t d  = (cv >= 128U) ? (cv - 128U) : (128U - cv);
            if (d > cm) cm = d;
        }
    }
    return ((ym + 2U * cm) <= 2U) ? 1U : 0U;
}

static XM6_NOINLINE void still_s3_ycc_to_rgb_tile(const uint8_t * XM6_RESTRICT y_row,
                                                  const uint8_t * XM6_RESTRICT c_row,
                                                  uint8_t * XM6_RESTRICT r_out,
                                                  uint8_t * XM6_RESTRICT g_out,
                                                  uint8_t * XM6_RESTRICT b_out,
                                                  uint32_t tn,
                                                  uint32_t is_bt2020)
{
    uint32_t i = 0U;
    const short k_cr_r = is_bt2020 ? (short)(121 << 7) : (short)(103 << 7);
    const short k_cb_b = is_bt2020 ? (short)(226 << 7) : (short)(198 << 7);
    const short k_cb_g = is_bt2020 ? (short)( 42 << 7) : (short)( 88 << 7);
    const short k_cr_g = is_bt2020 ? (short)(146 << 7) : (short)(183 << 7);
#if defined(__cevaxm6__)
    for (; i + 32U <= tn; i += 32U) {
        uchar32 y32 = *(const uchar32 *)(y_row + i);
        uchar32 c32 = *(const uchar32 *)(c_row + i);
        short16 cb  = (short16)vdeinterleave(c32) - (short16)128;
        short16 crv = (short16)vdeinterleave(odd, c32) - (short16)128;
        short16 y0  = (short16)vdeinterleave(y32);
        short16 y1  = (short16)vdeinterleave(odd, y32);

        short16 off_r = crv + xm6_sqrdmulh_s(crv, k_cr_r);
        short16 off_b = cb  + xm6_sqrdmulh_s(cb,  k_cb_b);
        short16 off_g = -(xm6_sqrdmulh_s(cb, k_cb_g) + xm6_sqrdmulh_s(crv, k_cr_g));

        *(uchar32 *)(r_out + i) = xm6_clip_interleave_u8((short16)(y0 + off_r), (short16)(y1 + off_r));
        *(uchar32 *)(g_out + i) = xm6_clip_interleave_u8((short16)(y0 + off_g), (short16)(y1 + off_g));
        *(uchar32 *)(b_out + i) = xm6_clip_interleave_u8((short16)(y0 + off_b), (short16)(y1 + off_b));
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; i + 2U <= tn; i += 2U) {
        int16_t cb  = (int16_t)((int32_t)c_row[i] - 128);
        int16_t crv = (int16_t)((int32_t)c_row[i + 1U] - 128);
        int32_t off_r = (int32_t)crv + sqrdmulh_s16_fast(crv, k_cr_r);
        int32_t off_b = (int32_t)cb  + sqrdmulh_s16_fast(cb,  k_cb_b);
        int32_t off_g = -(sqrdmulh_s16_fast(cb, k_cb_g) +
                          sqrdmulh_s16_fast(crv, k_cr_g));
        int32_t y0 = (int32_t)y_row[i], y1 = (int32_t)y_row[i + 1U];
        r_out[i] = clamp_u8(y0 + off_r); r_out[i + 1U] = clamp_u8(y1 + off_r);
        g_out[i] = clamp_u8(y0 + off_g); g_out[i + 1U] = clamp_u8(y1 + off_g);
        b_out[i] = clamp_u8(y0 + off_b); b_out[i + 1U] = clamp_u8(y1 + off_b);
    }
}

/* Deduplicated branchless RGB delta -> 8-bit YCbCr tile loop (1 SWP main pass + tiny chroma pass!) */
static XM6_NOINLINE void still_s3_rgb_delta_to_ycc_tile(uint8_t * XM6_RESTRICT y_row,
                                                        uint8_t * XM6_RESTRICT c_row,
                                                        Xm6StillV2IdmWs *idm, uint32_t x_off,
                                                        uint32_t tn, uint32_t cmode)
{
    const uint8_t * XM6_RESTRICT r_in  = idm->s3.tile_rgb_in[0];
    const uint8_t * XM6_RESTRICT g_in  = idm->s3.tile_rgb_in[1];
    const uint8_t * XM6_RESTRICT b_in  = idm->s3.tile_rgb_in[2];
    const uint8_t * XM6_RESTRICT r_out = idm->s3.tile_rgb_out[0];
    const uint8_t * XM6_RESTRICT g_out = idm->s3.tile_rgb_out[1];
    const uint8_t * XM6_RESTRICT b_out = idm->s3.tile_rgb_out[2];
    int16_t * XM6_RESTRICT dcb_stash   = idm->s3.dcb_stash + (x_off >> 1);
    int16_t * XM6_RESTRICT dcr_stash   = idm->s3.dcr_stash + (x_off >> 1);
    uint32_t i = 0U;
#if defined(__cevaxm6__)
    int16_t * XM6_RESTRICT cb_dst = (cmode == HDF_CHROMA_420_EVEN)
                                  ? dcb_stash
                                  : (int16_t *)(void *)idm->s3.tile_u;
    int16_t * XM6_RESTRICT cr_dst = (cmode == HDF_CHROMA_420_EVEN)
                                  ? dcr_stash
                                  : ((int16_t *)(void *)idm->s3.tile_u + (HDF_STILL_TILE_PX >> 1));
    XM6_NO_UNROLL
    for (; i + 32U <= tn; i += 32U) {
        uchar32 ri = *(const uchar32 *)(r_in + i);
        uchar32 gi = *(const uchar32 *)(g_in + i);
        uchar32 bi = *(const uchar32 *)(b_in + i);
        uchar32 ro = *(const uchar32 *)(r_out + i);
        uchar32 go = *(const uchar32 *)(g_out + i);
        uchar32 bo = *(const uchar32 *)(b_out + i);

        short16 dR0 = (short16)vdeinterleave(ro)      - (short16)vdeinterleave(ri);
        short16 dR1 = (short16)vdeinterleave(odd, ro) - (short16)vdeinterleave(odd, ri);
        short16 dG0 = (short16)vdeinterleave(go)      - (short16)vdeinterleave(gi);
        short16 dG1 = (short16)vdeinterleave(odd, go) - (short16)vdeinterleave(odd, gi);
        short16 dB0 = (short16)vdeinterleave(bo)      - (short16)vdeinterleave(bi);
        short16 dB1 = (short16)vdeinterleave(odd, bo) - (short16)vdeinterleave(odd, bi);

        short16 dy0 = xm6_sqrdmulh_s(dR0, (short)(77 << 7)) + xm6_sqrdmulh_s(dG0, (short)(150 << 7)) + xm6_sqrdmulh_s(dB0, (short)(29 << 7));
        short16 dy1 = xm6_sqrdmulh_s(dR1, (short)(77 << 7)) + xm6_sqrdmulh_s(dG1, (short)(150 << 7)) + xm6_sqrdmulh_s(dB1, (short)(29 << 7));

        uchar32 y32 = *(const uchar32 *)(y_row + i);
        *(uchar32 *)(y_row + i) = xm6_clip_interleave_u8((short16)vdeinterleave(y32) + dy0,
                                                         (short16)vdeinterleave(odd, y32) + dy1);

        short16 pR = dR0 + dR1, pG = dG0 + dG1, pB = dB0 + dB1;
        *(short16 *)(cb_dst + (i >> 1)) = xm6_srshr2_s16(pB) - xm6_sqrdmulh_s(pR, (short)(43 << 6)) - xm6_sqrdmulh_s(pG, (short)(85 << 6));
        *(short16 *)(cr_dst + (i >> 1)) = xm6_srshr2_s16(pR) - xm6_sqrdmulh_s(pG, (short)(107 << 6)) - xm6_sqrdmulh_s(pB, (short)(21 << 6));
    }
    if (cmode != HDF_CHROMA_420_EVEN) {
        if (cmode == HDF_CHROMA_420_ODD) {
            XM6_NO_UNROLL
            for (uint32_t pj = 0U; pj < (i >> 1); pj += 16U) {
                *(short16 *)(cb_dst + pj) = vaddmpy(rnd, *(const short16 *)(dcb_stash + pj), *(const short16 *)(cb_dst + pj), (short)1, (unsigned char)1U);
                *(short16 *)(cr_dst + pj) = vaddmpy(rnd, *(const short16 *)(dcr_stash + pj), *(const short16 *)(cr_dst + pj), (short)1, (unsigned char)1U);
            }
        }
        XM6_NO_UNROLL
        for (uint32_t j = 0U; j < i; j += 32U) {
            uint32_t pj = j >> 1;
            uchar32 c32 = *(const uchar32 *)(c_row + j);
            *(uchar32 *)(c_row + j) = xm6_clip_interleave_u8((short16)vdeinterleave(c32) + *(const short16 *)(cb_dst + pj),
                                                             (short16)vdeinterleave(odd, c32) + *(const short16 *)(cr_dst + pj));
        }
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; i + 2U <= tn; i += 2U) {
        int16_t dR0 = (int16_t)((int32_t)r_out[i]      - (int32_t)r_in[i]);
        int16_t dG0 = (int16_t)((int32_t)g_out[i]      - (int32_t)g_in[i]);
        int16_t dB0 = (int16_t)((int32_t)b_out[i]      - (int32_t)b_in[i]);
        int16_t dR1 = (int16_t)((int32_t)r_out[i + 1U] - (int32_t)r_in[i + 1U]);
        int16_t dG1 = (int16_t)((int32_t)g_out[i + 1U] - (int32_t)g_in[i + 1U]);
        int16_t dB1 = (int16_t)((int32_t)b_out[i + 1U] - (int32_t)b_in[i + 1U]);

        int32_t dy0 = (int32_t)sqrdmulh_s16_fast(dR0, (int16_t)(77 << 7)) +
                      (int32_t)sqrdmulh_s16_fast(dG0, (int16_t)(150 << 7)) +
                      (int32_t)sqrdmulh_s16_fast(dB0, (int16_t)(29 << 7));
        int32_t dy1 = (int32_t)sqrdmulh_s16_fast(dR1, (int16_t)(77 << 7)) +
                      (int32_t)sqrdmulh_s16_fast(dG1, (int16_t)(150 << 7)) +
                      (int32_t)sqrdmulh_s16_fast(dB1, (int16_t)(29 << 7));
        y_row[i]      = clamp_u8((int32_t)y_row[i]      + dy0);
        y_row[i + 1U] = clamp_u8((int32_t)y_row[i + 1U] + dy1);

        int16_t pR = (int16_t)(dR0 + dR1), pG = (int16_t)(dG0 + dG1), pB = (int16_t)(dB0 + dB1);
        int16_t dcb = (int16_t)(srshr2_s16_fast(pB) - sqrdmulh_s16_fast(pR, (int16_t)(43 << 6)) - sqrdmulh_s16_fast(pG, (int16_t)(85 << 6)));
        int16_t dcr = (int16_t)(srshr2_s16_fast(pR) - sqrdmulh_s16_fast(pG, (int16_t)(107 << 6)) - sqrdmulh_s16_fast(pB, (int16_t)(21 << 6)));

        uint32_t pair_idx = i >> 1;
        if (cmode == HDF_CHROMA_420_EVEN) {
            dcb_stash[pair_idx] = dcb;
            dcr_stash[pair_idx] = dcr;
        } else {
            int16_t cb_d = dcb, cr_d = dcr;
            if (cmode == HDF_CHROMA_420_ODD) {
                cb_d = srshr1_s16_fast((int16_t)(dcb_stash[pair_idx] + cb_d));
                cr_d = srshr1_s16_fast((int16_t)(dcr_stash[pair_idx] + cr_d));
            }
            c_row[i]      = clamp_u8((int32_t)c_row[i]      + (int32_t)cb_d);
            c_row[i + 1U] = clamp_u8((int32_t)c_row[i + 1U] + (int32_t)cr_d);
        }
    }
}

/* Vectorized 256-bit VPU BT.2020 NCL 10-bit RGB bloom delta -> 10-bit YCbCr [0..1023] update.
 * Uses exact 32-bit int16 MAC accumulators (vmpy/vmac(rnd,...)) for 0-LSB bit-exactness across
 * ALL (dR,dG,dB) in [-255..255]^3 and ALL y10,c10 in [0..1023] with ZERO extra .rodata! */
static XM6_NOINLINE void still_s3_rgb_delta_to_ycc_10b_tile(uint16_t * XM6_RESTRICT y10_row,
                                                            uint16_t * XM6_RESTRICT c10_row,
                                                            uint8_t * XM6_RESTRICT y8_row,
                                                            Xm6StillV2IdmWs *idm, uint32_t x_off,
                                                            uint32_t tn, uint32_t cmode)
{
    const uint8_t * XM6_RESTRICT r_in  = idm->s3.tile_rgb_in[0];
    const uint8_t * XM6_RESTRICT g_in  = idm->s3.tile_rgb_in[1];
    const uint8_t * XM6_RESTRICT b_in  = idm->s3.tile_rgb_in[2];
    const uint8_t * XM6_RESTRICT r_out = idm->s3.tile_rgb_out[0];
    const uint8_t * XM6_RESTRICT g_out = idm->s3.tile_rgb_out[1];
    const uint8_t * XM6_RESTRICT b_out = idm->s3.tile_rgb_out[2];
    int16_t * XM6_RESTRICT dcb_stash   = idm->s3.dcb_stash + (x_off >> 1);
    int16_t * XM6_RESTRICT dcr_stash   = idm->s3.dcr_stash + (x_off >> 1);
    uint32_t i = 0U;
#if defined(__cevaxm6__)
    const Xm6ConstPool *cp = xm6_cp_ptr();
    const uchar32 ev16   = *(const uchar32 *)cp->even16;
    const uchar32 od16   = *(const uchar32 *)cp->odd16;
    const uchar32 ilv_lo = *(const uchar32 *)cp->interleave_lo;
    const uchar32 ilv_hi = *(const uchar32 *)cp->interleave_hi;
    int16_t * XM6_RESTRICT cb_dst = (cmode == HDF_CHROMA_420_EVEN)
                                  ? dcb_stash
                                  : (int16_t *)(void *)idm->s3.tile_u;
    int16_t * XM6_RESTRICT cr_dst = (cmode == HDF_CHROMA_420_EVEN)
                                  ? dcr_stash
                                  : ((int16_t *)(void *)idm->s3.tile_u + (HDF_STILL_TILE_PX >> 1));
    XM6_NO_UNROLL
    for (; i + 32U <= tn; i += 32U) {
        uchar32 ri = *(const uchar32 *)(r_in + i);
        uchar32 gi = *(const uchar32 *)(g_in + i);
        uchar32 bi = *(const uchar32 *)(b_in + i);
        uchar32 ro = *(const uchar32 *)(r_out + i);
        uchar32 go = *(const uchar32 *)(g_out + i);
        uchar32 bo = *(const uchar32 *)(b_out + i);

        short16 dR0 = (short16)vdeinterleave(ro)      - (short16)vdeinterleave(ri);
        short16 dR1 = (short16)vdeinterleave(odd, ro) - (short16)vdeinterleave(odd, ri);
        short16 dG0 = (short16)vdeinterleave(go)      - (short16)vdeinterleave(gi);
        short16 dG1 = (short16)vdeinterleave(odd, go) - (short16)vdeinterleave(odd, gi);
        short16 dB0 = (short16)vdeinterleave(bo)      - (short16)vdeinterleave(bi);
        short16 dB1 = (short16)vdeinterleave(odd, bo) - (short16)vdeinterleave(odd, bi);

        short16 dy0 = vmac(rnd, dB0, (short)15, (unsigned char)6U, vmac(dG0, (short)174, vmpy(dR0, (short)67)));
        short16 dy1 = vmac(rnd, dB1, (short)15, (unsigned char)6U, vmac(dG1, (short)174, vmpy(dR1, (short)67)));

        ushort16 y10_lo = *(const ushort16 *)(y10_row + i);
        ushort16 y10_hi = *(const ushort16 *)(y10_row + i + 16U);
        short16 ny0 = vclip((short16)(vperm(y10_lo, y10_hi, ev16) + dy0), (short)0, (short)1023);
        short16 ny1 = vclip((short16)(vperm(y10_lo, y10_hi, od16) + dy1), (short)0, (short)1023);
        *(ushort16 *)(y10_row + i)       = (ushort16)vperm(ny0, ny1, ilv_lo);
        *(ushort16 *)(y10_row + i + 16U) = (ushort16)vperm(ny0, ny1, ilv_hi);
        *(uchar32 *)(y8_row + i) = vinterleave((ushort16)vshiftr(ny0, (unsigned char)2U),
                                               (ushort16)vshiftr(ny1, (unsigned char)2U));

        short16 pR = dR0 + dR1, pG = dG0 + dG1, pB = dB0 + dB1;
        *(short16 *)(cb_dst + (i >> 1)) = pB - vmac(rnd, pG, (short)92, (unsigned char)7U, vmpy(pR, (short)36));
        *(short16 *)(cr_dst + (i >> 1)) = pR - vmac(rnd, pB, (short)10, (unsigned char)7U, vmpy(pG, (short)118));
    }
    if (cmode != HDF_CHROMA_420_EVEN) {
        if (cmode == HDF_CHROMA_420_ODD) {
            XM6_NO_UNROLL
            for (uint32_t pj = 0U; pj < (i >> 1); pj += 16U) {
                *(short16 *)(cb_dst + pj) = vaddmpy(rnd, *(const short16 *)(dcb_stash + pj), *(const short16 *)(cb_dst + pj), (short)1, (unsigned char)1U);
                *(short16 *)(cr_dst + pj) = vaddmpy(rnd, *(const short16 *)(dcr_stash + pj), *(const short16 *)(cr_dst + pj), (short)1, (unsigned char)1U);
            }
        }
        XM6_NO_UNROLL
        for (uint32_t j = 0U; j < i; j += 32U) {
            uint32_t pj = j >> 1;
            ushort16 c10_lo = *(const ushort16 *)(c10_row + j);
            ushort16 c10_hi = *(const ushort16 *)(c10_row + j + 16U);
            short16 ncb = vclip((short16)(vperm(c10_lo, c10_hi, ev16) + *(const short16 *)(cb_dst + pj)), (short)0, (short)1023);
            short16 ncr = vclip((short16)(vperm(c10_lo, c10_hi, od16) + *(const short16 *)(cr_dst + pj)), (short)0, (short)1023);
            *(ushort16 *)(c10_row + j)       = (ushort16)vperm(ncb, ncr, ilv_lo);
            *(ushort16 *)(c10_row + j + 16U) = (ushort16)vperm(ncb, ncr, ilv_hi);
        }
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; i + 2U <= tn; i += 2U) {
        int32_t dR0 = (int32_t)r_out[i]      - (int32_t)r_in[i];
        int32_t dG0 = (int32_t)g_out[i]      - (int32_t)g_in[i];
        int32_t dB0 = (int32_t)b_out[i]      - (int32_t)b_in[i];
        int32_t dR1 = (int32_t)r_out[i + 1U] - (int32_t)r_in[i + 1U];
        int32_t dG1 = (int32_t)g_out[i + 1U] - (int32_t)g_in[i + 1U];
        int32_t dB1 = (int32_t)b_out[i + 1U] - (int32_t)b_in[i + 1U];

        int32_t dy0 = ashr_s32(67 * dR0 + 174 * dG0 + 15 * dB0 + 32, 6U);
        int32_t dy1 = ashr_s32(67 * dR1 + 174 * dG1 + 15 * dB1 + 32, 6U);
        uint16_t ny0 = clamp_u10((int32_t)y10_row[i]      + dy0);
        uint16_t ny1 = clamp_u10((int32_t)y10_row[i + 1U] + dy1);
        y10_row[i]      = ny0;
        y10_row[i + 1U] = ny1;
        y8_row[i]       = (uint8_t)(ny0 >> 2);
        y8_row[i + 1U]  = (uint8_t)(ny1 >> 2);

        int32_t pR = dR0 + dR1, pG = dG0 + dG1, pB = dB0 + dB1;
        int16_t dcb = (int16_t)(pB - ashr_s32(36 * pR + 92 * pG + 64, 7U));
        int16_t dcr = (int16_t)(pR - ashr_s32(118 * pG + 10 * pB + 64, 7U));
        uint32_t pair_idx = i >> 1;
        if (cmode == HDF_CHROMA_420_EVEN) {
            dcb_stash[pair_idx] = dcb;
            dcr_stash[pair_idx] = dcr;
        } else {
            int16_t cb_d = dcb, cr_d = dcr;
            if (cmode == HDF_CHROMA_420_ODD) {
                cb_d = srshr1_s16_fast((int16_t)(dcb_stash[pair_idx] + cb_d));
                cr_d = srshr1_s16_fast((int16_t)(dcr_stash[pair_idx] + cr_d));
            }
            c10_row[i]      = clamp_u10((int32_t)c10_row[i]      + (int32_t)cb_d);
            c10_row[i + 1U] = clamp_u10((int32_t)c10_row[i + 1U] + (int32_t)cr_d);
        }
    }
}

static XM6_NOINLINE uint32_t still_s3_composite_row_tiled(uint8_t *y_row, uint8_t *c_row,
                                                          uint16_t *y10_row, uint16_t *c10_row,
                                                          Xm6StillV2IdmWs *idm,
                                                          uint32_t x_start, uint32_t span_w,
                                                          uint32_t flags,
                                                          Z8Xm6HdfProfile *prof)
{
    uint32_t lvl_idx   = flags & 0xFU;
    uint32_t mono      = (flags >> 4) & 1U;
    uint32_t cmode     = (flags >> 8) & 0xFU;
    uint32_t use_vperm = (flags >> 12) & 1U;
    uint32_t vrow_nz   = (flags >> 16) & 1U;
    uint32_t is_10bit  = (y10_row != NULL) ? 1U : 0U;
    uint32_t row_modified = 0U;
    uint32_t zeroed_tile_s = 0U;

    for (uint32_t off = 0U; off < span_w; ) {
        uint32_t x   = x_start + off;
        uint32_t rem = span_w - off;
        uint32_t tn  = (rem > HDF_STILL_TILE_PX) ? HDF_STILL_TILE_PX : rem;
        if (prof) prof->total_s3_tiles += 1U;

        uint32_t s_nz = 0U;
        if (vrow_nz) {
            s_nz = still_tile_hlerp_q15(idm, x, tn, mono, use_vperm);
        }

        if (!s_nz && (mono || cmode != HDF_CHROMA_420_ODD) &&
            still_tile_is_black(y_row + off, c_row + off, tn, mono)) {
            if (!mono && cmode == HDF_CHROMA_420_EVEN) {
                memset(idm->s3.dcb_stash + (x >> 1), 0, (size_t)(tn >> 1) * sizeof(int16_t));
                memset(idm->s3.dcr_stash + (x >> 1), 0, (size_t)(tn >> 1) * sizeof(int16_t));
            }
            if (prof) prof->dark_fastpath_tiles += 1U;
            off += tn;
            continue;
        }

        if (!vrow_nz && !zeroed_tile_s) {
            memset(idm->s3.tile_s, 0, sizeof(idm->s3.tile_s));
            zeroed_tile_s = 1U;
        }

        row_modified = 1U;

        if (mono) {
            if (is_10bit) {
                uint8_t *out8 = idm->s3.tile_rgb_out[0];
                xm6_comp_planar_u15(y_row + off, idm->s3.tile_s[0], idm->s3.tile_u, out8, tn, lvl_idx);
                uint32_t k = 0U;
#if defined(__cevaxm6__)
                const Xm6ConstPool *cp = xm6_cp_ptr();
                const uchar32 ev16   = *(const uchar32 *)cp->even16;
                const uchar32 od16   = *(const uchar32 *)cp->odd16;
                const uchar32 ilv_lo = *(const uchar32 *)cp->interleave_lo;
                const uchar32 ilv_hi = *(const uchar32 *)cp->interleave_hi;
                XM6_NO_UNROLL
                for (; k + 32U <= tn; k += 32U) {
                    uchar32 yi = *(const uchar32 *)(y_row + off + k);
                    uchar32 yo = *(const uchar32 *)(out8 + k);
                    short16 d0 = vshiftl((short16)((short16)vdeinterleave(yo)      - (short16)vdeinterleave(yi)),      (char)2);
                    short16 d1 = vshiftl((short16)((short16)vdeinterleave(odd, yo) - (short16)vdeinterleave(odd, yi)), (char)2);
                    ushort16 y10_lo = *(const ushort16 *)(y10_row + off + k);
                    ushort16 y10_hi = *(const ushort16 *)(y10_row + off + k + 16U);
                    short16 ny0 = vclip((short16)(vperm(y10_lo, y10_hi, ev16) + d0), (short)0, (short)1023);
                    short16 ny1 = vclip((short16)(vperm(y10_lo, y10_hi, od16) + d1), (short)0, (short)1023);
                    *(ushort16 *)(y10_row + off + k)       = (ushort16)vperm(ny0, ny1, ilv_lo);
                    *(ushort16 *)(y10_row + off + k + 16U) = (ushort16)vperm(ny0, ny1, ilv_hi);
                    *(uchar32 *)(y_row + off + k) = vinterleave((ushort16)vshiftr(ny0, (unsigned char)2U),
                                                                (ushort16)vshiftr(ny1, (unsigned char)2U));
                }
#endif
                XM6_NO_VEC_UNROLL
                for (; k < tn; ++k) {
                    int32_t dy = ((int32_t)out8[k] - (int32_t)y_row[off + k]) << 2;
                    uint16_t ny = clamp_u10((int32_t)y10_row[off + k] + dy);
                    y10_row[off + k] = ny;
                    y_row[off + k] = (uint8_t)(ny >> 2);
                }
            } else {
                xm6_comp_planar_u15(y_row + off, idm->s3.tile_s[0], idm->s3.tile_u, y_row + off, tn, lvl_idx);
            }
        } else {
            still_s3_ycc_to_rgb_tile(y_row + off, c_row + off,
                                     idm->s3.tile_rgb_in[0], idm->s3.tile_rgb_in[1], idm->s3.tile_rgb_in[2],
                                     tn, is_10bit);
            xm6_comp_planar_u15(idm->s3.tile_rgb_in[0], idm->s3.tile_s[0], idm->s3.tile_u, idm->s3.tile_rgb_out[0], tn, lvl_idx);
            xm6_comp_planar_u15(idm->s3.tile_rgb_in[1], idm->s3.tile_s[1], idm->s3.tile_u, idm->s3.tile_rgb_out[1], tn, lvl_idx);
            xm6_comp_planar_u15(idm->s3.tile_rgb_in[2], idm->s3.tile_s[2], idm->s3.tile_u, idm->s3.tile_rgb_out[2], tn, lvl_idx);
            if (is_10bit) {
                still_s3_rgb_delta_to_ycc_10b_tile(y10_row + off, c10_row + off, y_row + off, idm, x, tn, cmode);
            } else {
                still_s3_rgb_delta_to_ycc_tile(y_row + off, c_row + off, idm, x, tn, cmode);
            }
        }
        off += tn;
    }

    if (!row_modified && prof) {
        prof->dark_skipped_rows += 1U;
    }
    return row_modified;
}

/* Vectorized STILL Stage 1 block-accumulation & division helpers (shrinks run_still_general & crushes s1_step>1!) */
#if defined(__cevaxm6__)
static XM6_NOINLINE uint32_t still_s1_acc_ch_vec(const uint16_t * XM6_RESTRICT src,
                                                 uint32_t * XM6_RESTRICT acc,
                                                 uint32_t n_full_blocks,
                                                 uint32_t step_k)
{
    uint32_t gx = 0U, k = 0U;
    if (step_k == 6U) {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        const uchar32 s3_0 = *(const uchar32 *)cp->str3_0;
        const uchar32 s3_1 = *(const uchar32 *)cp->str3_1;
        const uchar32 s3_2 = *(const uchar32 *)cp->str3_2;
        const uchar32 ev   = *(const uchar32 *)cp->even16;
        const uchar32 od   = *(const uchar32 *)cp->odd16;
        XM6_NO_UNROLL
        for (; gx + 8U <= n_full_blocks; gx += 8U, k += 48U) {
            ushort16 r0 = *(const ushort16 *)(src + k),       r1 = *(const ushort16 *)(src + k + 16U);
            ushort16 r2 = *(const ushort16 *)(src + k + 24U), r3 = *(const ushort16 *)(src + k + 40U);
            uint8 ra = (uint8)vcast(((ushort16)vperm(r0, r1, s3_0)).lo)
                     + (uint8)vcast(((ushort16)vperm(r0, r1, s3_1)).lo)
                     + (uint8)vcast(((ushort16)vperm(r0, r1, s3_2)).lo);
            uint8 rb = (uint8)vcast(((ushort16)vperm(r2, r3, s3_0)).lo)
                     + (uint8)vcast(((ushort16)vperm(r2, r3, s3_1)).lo)
                     + (uint8)vcast(((ushort16)vperm(r2, r3, s3_2)).lo);
            *(uint8 *)(acc + gx) = *(const uint8 *)(acc + gx) + (uint8)vperm(ra, rb, ev) + (uint8)vperm(ra, rb, od);
        }
    } else if (step_k == 3U) {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        const uchar32 s3_0 = *(const uchar32 *)cp->str3_0;
        const uchar32 s3_1 = *(const uchar32 *)cp->str3_1;
        const uchar32 s3_2 = *(const uchar32 *)cp->str3_2;
        XM6_NO_UNROLL
        for (; gx + 8U <= n_full_blocks; gx += 8U, k += 24U) {
            ushort16 r0 = *(const ushort16 *)(src + k), r1 = *(const ushort16 *)(src + k + 16U);
            *(uint8 *)(acc + gx) = *(const uint8 *)(acc + gx)
                + (uint8)vcast(((ushort16)vperm(r0, r1, s3_0)).lo)
                + (uint8)vcast(((ushort16)vperm(r0, r1, s3_1)).lo)
                + (uint8)vcast(((ushort16)vperm(r0, r1, s3_2)).lo);
        }
    } else if (step_k == 4U) {
        const Xm6ConstPool *cp = xm6_cp_ptr();
        const uchar32 ev = *(const uchar32 *)cp->even16;
        const uchar32 od = *(const uchar32 *)cp->odd16;
        for (; gx + 8U <= n_full_blocks; gx += 8U, k += 32U) {
            uint8 ra = vintrasum(sum2, *(const ushort16 *)(src + k));
            uint8 rb = vintrasum(sum2, *(const ushort16 *)(src + k + 16U));
            *(uint8 *)(acc + gx) = *(const uint8 *)(acc + gx) + (uint8)vperm(ra, rb, ev) + (uint8)vperm(ra, rb, od);
        }
    } else if (step_k == 2U) {
        for (; gx + 8U <= n_full_blocks; gx += 8U, k += 16U) {
            *(uint8 *)(acc + gx) = *(const uint8 *)(acc + gx) + vintrasum(sum2, *(const ushort16 *)(src + k));
        }
    }
    return gx;
}

static XM6_MINSIZE uint32_t still_s1_acc_blocks_vec(const uint16_t * XM6_RESTRICT lr,
                                                    const uint16_t * XM6_RESTRICT lg,
                                                    const uint16_t * XM6_RESTRICT lb,
                                                    uint32_t * XM6_RESTRICT ar,
                                                    uint32_t * XM6_RESTRICT ag,
                                                    uint32_t * XM6_RESTRICT ab,
                                                    uint32_t n_full_blocks,
                                                    uint32_t step_k)
{
    uint32_t done = still_s1_acc_ch_vec(lr, ar, n_full_blocks, step_k);
    if (done > 0U) {
        still_s1_acc_ch_vec(lg, ag, n_full_blocks, step_k);
        still_s1_acc_ch_vec(lb, ab, n_full_blocks, step_k);
    }
    return done;
}

static XM6_MINSIZE uint32_t still_s1_div_row_vec(const uint32_t * XM6_RESTRICT acc_r,
                                                  const uint32_t * XM6_RESTRICT acc_g,
                                                  const uint32_t * XM6_RESTRICT acc_b,
                                                  uint16_t * XM6_RESTRICT gr_row,
                                                  uint16_t * XM6_RESTRICT gg_row,
                                                  uint16_t * XM6_RESTRICT gb_row,
                                                  uint32_t full_gw, uint32_t area,
                                                  uint32_t ch_nz[3])
{
    uint32_t mul   = xm6_rcp_u32_plus1(area);
    uint8    vhalf = (uint8)(area >> 1);
    ushort16 or_r = (ushort16)0U, or_g = (ushort16)0U, or_b = (ushort16)0U;
    uint32_t gx = 0U;
    XM6_NO_UNROLL
    for (; gx + 16U <= full_gw; gx += 16U) {
        uint16 qr, qg, qb;
        qr.lo = vmpy(msb, (uint8)(*(const uint8 *)(acc_r + gx)      + vhalf), mul);
        qr.hi = vmpy(msb, (uint8)(*(const uint8 *)(acc_r + gx + 8U) + vhalf), mul);
        qg.lo = vmpy(msb, (uint8)(*(const uint8 *)(acc_g + gx)      + vhalf), mul);
        qg.hi = vmpy(msb, (uint8)(*(const uint8 *)(acc_g + gx + 8U) + vhalf), mul);
        qb.lo = vmpy(msb, (uint8)(*(const uint8 *)(acc_b + gx)      + vhalf), mul);
        qb.hi = vmpy(msb, (uint8)(*(const uint8 *)(acc_b + gx + 8U) + vhalf), mul);
        ushort16 vr = vcast(satu, qr), vg = vcast(satu, qg), vb = vcast(satu, qb);
        *(ushort16 *)(gr_row + gx) = vr;
        *(ushort16 *)(gg_row + gx) = vg;
        *(ushort16 *)(gb_row + gx) = vb;
        or_r = or_r | vr; or_g = or_g | vg; or_b = or_b | vb;
    }
    if (vcmp(neq, or_r, (unsigned short)0U) != 0U) ch_nz[0] = 1U;
    if (vcmp(neq, or_g, (unsigned short)0U) != 0U) ch_nz[1] = 1U;
    if (vcmp(neq, or_b, (unsigned short)0U) != 0U) ch_nz[2] = 1U;
    return gx;
}
#endif

typedef struct {
    const Z8Xm6HdfParams     *in;
    const Z8Xm6HdfOutParam   *out;
    Xm6StillV2IdmWs          *idm;
    Xm6StillV2ExtWs          *ext;
    const HdfDmaCtx          *dma;
    Z8Xm6HdfProfile          *prof;
    const HdfPreset          *pr;
    const HdfStylePreset     *sp;
    const Z8Xm6StillSubParam *sub;
    StillPyrCfg               pyr;
    uint16_t width, height, s1_sub_w, b;
    uint16_t s1_gy_start, s1_gy_end;
    uint16_t s3_row_start, s3_row_end;
    uint16_t src_row_origin, dst_row_origin;
    uint8_t  is_nv12, is_10bit, mono, lvl_idx, s1_step, s1_sh, s1_mask;
    uint8_t  stage_mask, buf_shifted, explicit_in_place, fused_grain;
    uint32_t ch_nz[3];
    uint32_t grain_halo_y_end;
    uint32_t grain_halo_bank;
} StillRunCtx;

static inline uint32_t still_mod5(uint32_t v)
{
    uint32_t q = (v * 52429U) >> 18;
    return v - q * 5U;
}

static XM6_MINSIZE uint32_t still_reflect101(int32_t i, uint32_t n)
{
    if (n <= 1U) return 0U;
    int32_t max_i = (int32_t)(n - 1U);
    XM6_NO_VEC_UNROLL
    while (i < 0 || i > max_i) {
        if (i < 0) i = -i;
        if (i > max_i) i = 2 * max_i - i;
    }
    return (uint32_t)i;
}

static XM6_MINSIZE int32_t still_load_persist_hdr(StillRunCtx *ctx)
{
    Xm6StillPersistHdr *hdr = (Xm6StillPersistHdr *)(void *)ctx->idm;
    hdf_dma_1d_r(ctx->dma, hdr, (uint64_t)(uintptr_t)&ctx->ext->hdr, sizeof(*hdr));
    uint32_t lm = (uint32_t)ctx->in->level | ((uint32_t)ctx->mono << 8) |
                  ((uint32_t)ctx->is_nv12 << 16) | ((uint32_t)ctx->is_10bit << 20) |
                  ((uint32_t)ctx->in->style << 24);
    if (hdr->magic != Z8_XM6_HDF_STILL_EXT_MAGIC ||
        hdr->width != ctx->width || hdr->height != ctx->height ||
        hdr->gw != ctx->pyr.gw || hdr->gh != ctx->pyr.gh || hdr->gws != ctx->pyr.gws ||
        hdr->level_mono != lm) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    ctx->ch_nz[0]         = hdr->ch_nz[0];
    ctx->ch_nz[1]         = hdr->ch_nz[1];
    ctx->ch_nz[2]         = hdr->ch_nz[2];
    ctx->grain_halo_y_end = hdr->grain_halo_y_end;
    ctx->grain_halo_bank  = hdr->grain_halo_bank;
    return Z8_XM6_DSP_OK;
}

static XM6_MINSIZE void still_store_persist_hdr(const StillRunCtx *ctx,
                                                uint32_t grain_halo_y_end,
                                                uint32_t grain_halo_bank)
{
    Xm6StillPersistHdr *hdr = (Xm6StillPersistHdr *)(void *)ctx->idm;
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic            = Z8_XM6_HDF_STILL_EXT_MAGIC;
    hdr->width            = ctx->width;
    hdr->height           = ctx->height;
    hdr->gw               = ctx->pyr.gw;
    hdr->gh               = ctx->pyr.gh;
    hdr->gws              = ctx->pyr.gws;
    hdr->ch_nz[0]         = ctx->ch_nz[0];
    hdr->ch_nz[1]         = ctx->ch_nz[1];
    hdr->ch_nz[2]         = ctx->ch_nz[2];
    hdr->level_mono       = (uint32_t)ctx->in->level | ((uint32_t)ctx->mono << 8) |
                            ((uint32_t)ctx->is_nv12 << 16) | ((uint32_t)ctx->is_10bit << 20) |
                            ((uint32_t)ctx->in->style << 24);
    hdr->grain_halo_y_end = grain_halo_y_end;
    hdr->grain_halo_bank  = grain_halo_bank;
    hdf_dma_1d_w(ctx->dma, (uint64_t)(uintptr_t)&ctx->ext->hdr, hdr, sizeof(*hdr));
}

static XM6_MINSIZE void run_still_stage1(StillRunCtx *ctx)
{
    const Z8Xm6HdfParams *in = ctx->in;
    Xm6StillV2IdmWs *idm     = ctx->idm;
    Xm6StillV2ExtWs *ext     = ctx->ext;
    const HdfDmaCtx *dma     = ctx->dma;
    const HdfPreset *pr      = ctx->pr;
    const HdfStylePreset *sp = ctx->sp;
    uint32_t width    = ctx->width, height = ctx->height;
    uint32_t is_nv12  = ctx->is_nv12, is_10bit = ctx->is_10bit, mono = ctx->mono;
    (void)is_10bit;
    uint32_t b        = ctx->b, gw = ctx->pyr.gw, gws = ctx->pyr.gws;
    uint32_t s1_step  = ctx->s1_step, s1_sh = ctx->s1_sh, s1_mask = ctx->s1_mask, s1_sub_w = ctx->s1_sub_w;
    uint32_t sy_orig  = ctx->src_row_origin;
    uint32_t sc_orig  = is_nv12 ? (sy_orig >> 1) : sy_orig;

    uint32_t knee_q16      = in->knee_q16 ? (uint32_t)in->knee_q16 : (uint32_t)sp->knee_q16;
    uint16_t quad_inv_span = (knee_q16 == (uint32_t)sp->knee_q16)
                           ? sp->quad_inv_span
                           : (uint16_t)hdf_calc_quad_inv_span(knee_q16);
    uint32_t ev_gain_q8    = in->ev_gain_q8 ? (uint32_t)in->ev_gain_q8 : 256U;
    uint32_t neu_q8        = (in->neutrality_q8 == 0xFFFFU) ? (uint32_t)sp->neutrality_q8
                           : ((in->neutrality_q8 > 256U) ? 256U : (uint32_t)in->neutrality_q8);
    uint32_t src_q8        = 256U - neu_q8;

    uint64_t sy_base = in->src.plane_addr[0], sc_base = in->src.plane_addr[1];
    uint32_t sy_st   = (uint32_t)in->src.stride[0], sc_st = (uint32_t)in->src.stride[1];
    uint32_t ping = 0U;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    NikonDmaDesc d_r10;
    if (is_10bit) {
        uint32_t n3 = xm6_udiv32(width + 2U, 3U) * 3U;
        nikon_dma_prep_1d_mode(&d_r10, NIKON_DMA_CH_READ, n3, NIKON_DMA_DIR_E2I, NIKON_DMA_MODE_10B);
    }
#endif

    for (uint32_t gy = ctx->s1_gy_start; gy < ctx->s1_gy_end; ++gy) {
        uint32_t y_start = gy * b;
        uint32_t y_end   = y_start + b;
        if (y_end > height) y_end = height;
        uint32_t bh = y_end - y_start;

        memset(idm->s1.acc_r, 0, (size_t)gws * sizeof(uint32_t));
        memset(idm->s1.acc_g, 0, (size_t)gws * sizeof(uint32_t));
        memset(idm->s1.acc_b, 0, (size_t)gws * sizeof(uint32_t));

        uint32_t n_rows = 0U;
        uint32_t gy_any_nz = 0U;
        if (s1_step > 1U) {
            uint32_t y0 = y_start + ((bh >= s1_step) ? (s1_step >> 1) : 0U);
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
            uint32_t rx_tok[2] = { 0U, 0U };
            if (!is_10bit && y0 < y_end) {
                uint32_t b0 = ping & 1U;
                if (!mono) {
                    uint32_t cy0 = is_nv12 ? (y0 >> 1) : y0;
                    nikon_dma_1d_r_nosync(idm->s1.y_line[b0], sy_base + (uint64_t)(y0 - sy_orig) * sy_st, width);
                    rx_tok[b0] = nikon_dma_1d_r_async(idm->s1.c_line[b0], sc_base + (uint64_t)(cy0 - sc_orig) * sc_st, width);
                } else {
                    rx_tok[b0] = nikon_dma_1d_r_async(idm->s1.y_line[b0], sy_base + (uint64_t)(y0 - sy_orig) * sy_st, width);
                }
            }
#endif
            for (uint32_t y = y0; y < y_end; y += s1_step) {
                uint32_t bank = ping & 1U;
                ++ping;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                if (!is_10bit) {
                    nikon_dma_wait(NIKON_DMA_CH_READ, rx_tok[bank]);
                    uint32_t yn = y + s1_step;
                    if (yn < y_end) {
                        uint32_t nb = bank ^ 1U;
                        if (!mono) {
                            uint32_t cyn = is_nv12 ? (yn >> 1) : yn;
                            nikon_dma_1d_r_nosync(idm->s1.y_line[nb], sy_base + (uint64_t)(yn - sy_orig) * sy_st, width);
                            rx_tok[nb] = nikon_dma_1d_r_async(idm->s1.c_line[nb], sc_base + (uint64_t)(cyn - sc_orig) * sc_st, width);
                        } else {
                            rx_tok[nb] = nikon_dma_1d_r_async(idm->s1.y_line[nb], sy_base + (uint64_t)(yn - sy_orig) * sy_st, width);
                        }
                    }
                } else {
                    if (!mono) {
                        uint32_t cy = y >> 1;
                        nikon_dma_desc_r_nosync(idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                        uint32_t t10 = nikon_dma_desc_r_async(idm->s1.lg_row, sc_base + (uint64_t)(cy - sc_orig) * sc_st, &d_r10);
                        nikon_dma_wait(NIKON_DMA_CH_READ, t10);
                        zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                        zf_xm6_u10_to_u8_row(idm->s1.lg_row, idm->s1.c_line[bank], width);
                    } else {
                        nikon_dma_desc_r_sync(idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                        zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                    }
                }
#else
                if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                    if (!mono) {
                        uint32_t cy = y >> 1;
                        nikon_dma_desc_r_nosync(idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                        uint32_t t10 = nikon_dma_desc_r_async(idm->s1.lg_row, sc_base + (uint64_t)(cy - sc_orig) * sc_st, &d_r10);
                        nikon_dma_wait(NIKON_DMA_CH_READ, t10);
                        zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                        zf_xm6_u10_to_u8_row(idm->s1.lg_row, idm->s1.c_line[bank], width);
                    } else {
                        nikon_dma_desc_r_sync(idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                        zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                    }
#else
                    hdf_dma_1d_r_u10(dma, idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, width);
                    zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                    if (!mono) {
                        uint32_t cy = y >> 1;
                        hdf_dma_1d_r_u10(dma, idm->s1.lg_row, sc_base + (uint64_t)(cy - sc_orig) * sc_st, width);
                        zf_xm6_u10_to_u8_row(idm->s1.lg_row, idm->s1.c_line[bank], width);
                    }
#endif
                } else {
                    hdf_dma_1d_r(dma, idm->s1.y_line[bank], sy_base + (uint64_t)(y - sy_orig) * sy_st, width);
                    if (!mono) {
                        uint32_t cy = is_nv12 ? (y >> 1) : y;
                        hdf_dma_1d_r(dma, idm->s1.c_line[bank], sc_base + (uint64_t)(cy - sc_orig) * sc_st, width);
                    }
                }
#endif

                ++n_rows;
                if (still_row_is_exact_zero(idm->s1.y_line[bank], idm->s1.c_line[bank], width, mono)) {
                    continue;
                }
                gy_any_nz = 1U;

                still_s1_ycc_to_rgb_strided(idm->s1.y_line[bank], idm->s1.c_line[bank],
                                            idm->s1.r_row, idm->s1.g_row, idm->s1.b_row,
                                            s1_sub_w, s1_sh, mono);
                still_s1_extract_energy_row(idm->s1.r_row, idm->s1.g_row, idm->s1.b_row,
                                            idm->s1.lr_row, idm->s1.lg_row, idm->s1.lb_row,
                                            s1_sub_w, knee_q16, quad_inv_span, ev_gain_q8, src_q8, neu_q8,
                                            pr->boost_quad_q14, pr->boost_core_q14);

                const uint16_t * XM6_RESTRICT lr = idm->s1.lr_row;
                const uint16_t * XM6_RESTRICT lg = idm->s1.lg_row;
                const uint16_t * XM6_RESTRICT lb = idm->s1.lb_row;
                uint32_t * XM6_RESTRICT ar = idm->s1.acc_r;
                uint32_t * XM6_RESTRICT ag = idm->s1.acc_g;
                uint32_t * XM6_RESTRICT ab = idm->s1.acc_b;
                uint32_t gx = 0U, x0 = 0U;
#if defined(__cevaxm6__)
                if ((b & s1_mask) == 0U) {
                    uint32_t done = still_s1_acc_blocks_vec(lr, lg, lb, ar, ag, ab, xm6_udiv32(width, b), b >> s1_sh);
                    gx = done;
                    x0 = done * b;
                }
#endif
                for (; x0 < width; x0 += b, ++gx) {
                    uint32_t x1 = x0 + b;
                    if (x1 > width) x1 = width;
                    uint32_t k0 = (x0 + s1_mask) >> s1_sh;
                    uint32_t k1 = (x1 + s1_mask) >> s1_sh;
                    if (k0 >= k1) { k0 = (k1 > 0U) ? (k1 - 1U) : 0U; k1 = k0 + 1U; }
                    uint32_t sr = 0U, sg = 0U, sb = 0U;
                    XM6_NO_VEC_UNROLL
                    for (uint32_t k = k0; k < k1; ++k) {
                        sr += lr[k]; sg += lg[k]; sb += lb[k];
                    }
                    ar[gx] += sr; ag[gx] += sg; ab[gx] += sb;
                }
            }
        } else {
            for (uint32_t y = y_start; y < y_end; ++y) {
                uint32_t bank = ping & 1U;
                ++ping;
                if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                    if (!mono) {
                        uint32_t cy = y >> 1;
                        nikon_dma_desc_r_nosync(idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                        uint32_t t10 = nikon_dma_desc_r_async(idm->s1.lg_row, sc_base + (uint64_t)(cy - sc_orig) * sc_st, &d_r10);
                        nikon_dma_wait(NIKON_DMA_CH_READ, t10);
                        zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                        zf_xm6_u10_to_u8_row(idm->s1.lg_row, idm->s1.c_line[bank], width);
                    } else {
                        nikon_dma_desc_r_sync(idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                        zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                    }
#else
                    hdf_dma_1d_r_u10(dma, idm->s1.lr_row, sy_base + (uint64_t)(y - sy_orig) * sy_st, width);
                    zf_xm6_u10_to_u8_row(idm->s1.lr_row, idm->s1.y_line[bank], width);
                    if (!mono) {
                        uint32_t cy = y >> 1;
                        hdf_dma_1d_r_u10(dma, idm->s1.lg_row, sc_base + (uint64_t)(cy - sc_orig) * sc_st, width);
                        zf_xm6_u10_to_u8_row(idm->s1.lg_row, idm->s1.c_line[bank], width);
                    }
#endif
                } else {
                    hdf_dma_1d_r(dma, idm->s1.y_line[bank], sy_base + (uint64_t)(y - sy_orig) * sy_st, width);
                    if (!mono) {
                        uint32_t cy = is_nv12 ? (y >> 1) : y;
                        hdf_dma_1d_r(dma, idm->s1.c_line[bank], sc_base + (uint64_t)(cy - sc_orig) * sc_st, width);
                    }
                }
                if (still_row_is_exact_zero(idm->s1.y_line[bank], idm->s1.c_line[bank], width, mono)) {
                    continue;
                }
                gy_any_nz = 1U;

                still_s1_ycc_to_rgb_full(idm->s1.y_line[bank], idm->s1.c_line[bank],
                                         idm->s1.r_row, idm->s1.g_row, idm->s1.b_row, width, mono);
                still_s1_extract_energy_row(idm->s1.r_row, idm->s1.g_row, idm->s1.b_row,
                                            idm->s1.lr_row, idm->s1.lg_row, idm->s1.lb_row,
                                            width, knee_q16, quad_inv_span, ev_gain_q8, src_q8, neu_q8,
                                            pr->boost_quad_q14, pr->boost_core_q14);
                const uint16_t * XM6_RESTRICT lr = idm->s1.lr_row;
                const uint16_t * XM6_RESTRICT lg = idm->s1.lg_row;
                const uint16_t * XM6_RESTRICT lb = idm->s1.lb_row;
                uint32_t * XM6_RESTRICT ar = idm->s1.acc_r;
                uint32_t * XM6_RESTRICT ag = idm->s1.acc_g;
                uint32_t * XM6_RESTRICT ab = idm->s1.acc_b;
                uint32_t gx = 0U, x = 0U;
#if defined(__cevaxm6__)
                {
                    uint32_t done = still_s1_acc_blocks_vec(lr, lg, lb, ar, ag, ab, xm6_udiv32(width, b), b);
                    gx = done;
                    x  = done * b;
                }
#endif
                for (; x < width; x += b, ++gx) {
                    uint32_t bw = width - x;
                    if (bw > b) bw = b;
                    uint32_t sr = 0U, sg = 0U, sb = 0U;
                    XM6_NO_VEC_UNROLL
                    for (uint32_t k = 0U; k < bw; ++k) {
                        sr += lr[x + k]; sg += lg[x + k]; sb += lb[x + k];
                    }
                    ar[gx] += sr; ag[gx] += sg; ab[gx] += sb;
                }
            }
            n_rows = bh;
        }

        if (!gy_any_nz) {
            memset(idm->s1.gr_row, 0, (size_t)gws * 2U);
            if (!mono) {
                memset(idm->s1.gg_row, 0, (size_t)gws * 2U);
                memset(idm->s1.gb_row, 0, (size_t)gws * 2U);
            }
        } else {
            uint32_t gx = 0U;
#if defined(__cevaxm6__)
            if ((b & s1_mask) == 0U) {
                uint32_t area = (b >> s1_sh) * n_rows;
                if (area > 1U) {
                    gx = still_s1_div_row_vec(idm->s1.acc_r, idm->s1.acc_g, idm->s1.acc_b,
                                              idm->s1.gr_row, idm->s1.gg_row, idm->s1.gb_row,
                                              xm6_udiv32(width, b), area, ctx->ch_nz);
                }
            }
#endif
            XM6_NO_VEC_UNROLL
            for (; gx < gw; ++gx) {
                uint32_t area;
                if (s1_step > 1U) {
                    uint32_t x0 = gx * b;
                    uint32_t x1 = x0 + b;
                    if (x1 > width) x1 = width;
                    uint32_t k0    = (x0 + s1_mask) >> s1_sh;
                    uint32_t k1    = (x1 + s1_mask) >> s1_sh;
                    uint32_t cnt_x = (k1 > k0) ? (k1 - k0) : 1U;
                    area = cnt_x * n_rows;
                } else {
                    uint32_t bw = width - gx * b;
                    if (bw > b) bw = b;
                    area = bw * bh;
                }
                uint16_t vr, vg, vb;
                if (area == 1U) {
                    vr = (uint16_t)idm->s1.acc_r[gx];
                    vg = (uint16_t)idm->s1.acc_g[gx];
                    vb = (uint16_t)idm->s1.acc_b[gx];
                } else {
                    uint32_t half = area >> 1;
                    vr = (uint16_t)xm6_udiv32(idm->s1.acc_r[gx] + half, area);
                    vg = (uint16_t)xm6_udiv32(idm->s1.acc_g[gx] + half, area);
                    vb = (uint16_t)xm6_udiv32(idm->s1.acc_b[gx] + half, area);
                }
                idm->s1.gr_row[gx] = vr;
                idm->s1.gg_row[gx] = vg;
                idm->s1.gb_row[gx] = vb;
                if (vr) ctx->ch_nz[0] = 1U;
                if (vg) ctx->ch_nz[1] = 1U;
                if (vb) ctx->ch_nz[2] = 1U;
            }
            XM6_NO_VEC_UNROLL
            for (uint32_t p = gw; p < gws; ++p) {
                idm->s1.gr_row[p] = idm->s1.gr_row[gw - 1U];
                idm->s1.gg_row[p] = idm->s1.gg_row[gw - 1U];
                idm->s1.gb_row[p] = idm->s1.gb_row[gw - 1U];
            }
        }

        size_t goff = (size_t)gy * gws;
        hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_r + goff), idm->s1.gr_row, gws * 2U);
        if (!mono) {
            hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_g + goff), idm->s1.gg_row, gws * 2U);
            hdf_dma_1d_w(dma, (uint64_t)(uintptr_t)(ext->grid_b + goff), idm->s1.gb_row, gws * 2U);
        }
    }
}

static XM6_MINSIZE void run_still_stage2(const StillRunCtx *ctx)
{
    uint32_t ws[3];
    XM6_NO_VEC_UNROLL
    for (uint32_t c = 0U; c < 3U; ++c) {
        uint8_t wv = (ctx->in->white[c] == 0U) ? 255U : ctx->in->white[c];
        ws[c] = (wv == 255U) ? 256U : xm6_udiv32((uint32_t)wv * 256U + 127U, 255U);
    }
    if (ctx->ch_nz[0]) {
        still_build_channel_pyramid_idm(ctx->idm, ctx->ext->grid_r, &ctx->pyr, ws[0], ctx->dma);
    }
    if (!ctx->mono) {
        if (ctx->ch_nz[1]) {
            still_build_channel_pyramid_idm(ctx->idm, ctx->ext->grid_g, &ctx->pyr, ws[1], ctx->dma);
        }
        if (ctx->ch_nz[2]) {
            still_build_channel_pyramid_idm(ctx->idm, ctx->ext->grid_b, &ctx->pyr, ws[2], ctx->dma);
        }
    }
}

static inline uint32_t xm6_umod32(uint32_t n, uint32_t d)
{
    return n - xm6_udiv32(n, d) * d;
}

static XM6_NOINLINE XM6_MINSIZE uint32_t still_s3_hdf_one_row_slice(const StillRunCtx *ctx,
                                                 uint32_t y,
                                                 uint8_t *y_ptr, uint8_t *c_ptr,
                                                 uint16_t *y10_ptr, uint16_t *c10_ptr,
                                                 uint32_t x_start, uint32_t span_w,
                                                 uint32_t cmode,
                                                 uint32_t use_vperm,
                                                 uint32_t any_ch_nz,
                                                 uint32_t *cached_gy0,
                                                 uint32_t *cached_gy1)
{
    Xm6StillV2IdmWs *idm = ctx->idm;
    const HdfDmaCtx *dma = ctx->dma;
    uint32_t height = ctx->height;
    uint32_t mono  = ctx->mono;
    uint32_t gw    = ctx->pyr.gw, gh = ctx->pyr.gh, gws = ctx->pyr.gws;

    uint32_t gy0, gy1, fy_q8;
    still_vcoord_map(y, height, gh, &gy0, &gy1, &fy_q8);

    uint32_t vrow_nz = 0U;
    if (any_ch_nz) {
        if (gy0 != *cached_gy0) {
            hdf_dma_1d_r(dma, idm->s3.gr_r0, (uint64_t)(uintptr_t)(ctx->ext->grid_r + (size_t)gy0 * gws), gws * 2U);
            if (!mono) {
                hdf_dma_1d_r(dma, idm->s3.gg_r0, (uint64_t)(uintptr_t)(ctx->ext->grid_g + (size_t)gy0 * gws), gws * 2U);
                hdf_dma_1d_r(dma, idm->s3.gb_r0, (uint64_t)(uintptr_t)(ctx->ext->grid_b + (size_t)gy0 * gws), gws * 2U);
            }
            *cached_gy0 = gy0;
        }
        if (gy1 != *cached_gy1) {
            if (gy1 == gy0) {
                xm6_vpu_memcpy(idm->s3.gr_r1, idm->s3.gr_r0, gws * 2U);
                if (!mono) {
                    xm6_vpu_memcpy(idm->s3.gg_r1, idm->s3.gg_r0, gws * 2U);
                    xm6_vpu_memcpy(idm->s3.gb_r1, idm->s3.gb_r0, gws * 2U);
                }
            } else {
                hdf_dma_1d_r(dma, idm->s3.gr_r1, (uint64_t)(uintptr_t)(ctx->ext->grid_r + (size_t)gy1 * gws), gws * 2U);
                if (!mono) {
                    hdf_dma_1d_r(dma, idm->s3.gg_r1, (uint64_t)(uintptr_t)(ctx->ext->grid_g + (size_t)gy1 * gws), gws * 2U);
                    hdf_dma_1d_r(dma, idm->s3.gb_r1, (uint64_t)(uintptr_t)(ctx->ext->grid_b + (size_t)gy1 * gws), gws * 2U);
                }
            }
            *cached_gy1 = gy1;
        }

        vrow_nz |= still_vlerp_row(idm->s3.gr_r0, idm->s3.gr_r1, idm->s3.vrow_r, gw, fy_q8, HDF_VROW_PAD);
        if (!mono) {
            vrow_nz |= still_vlerp_row(idm->s3.gg_r0, idm->s3.gg_r1, idm->s3.vrow_g, gw, fy_q8, HDF_VROW_PAD);
            vrow_nz |= still_vlerp_row(idm->s3.gb_r0, idm->s3.gb_r1, idm->s3.vrow_b, gw, fy_q8, HDF_VROW_PAD);
        }
    }

    uint32_t flags = (uint32_t)ctx->lvl_idx | (mono << 4) | (cmode << 8) | (use_vperm << 12) | ((vrow_nz ? 1U : 0U) << 16);
    return still_s3_composite_row_tiled(y_ptr, c_ptr, y10_ptr, c10_ptr, idm, x_start, span_w, flags, ctx->prof);
}

static inline uint32_t still_s3_hdf_one_row(const StillRunCtx *ctx,
                                            uint32_t y,
                                            uint8_t *y_ptr, uint8_t *c_ptr,
                                            uint16_t *y10_ptr, uint16_t *c10_ptr,
                                            uint32_t cmode,
                                            uint32_t use_vperm,
                                            uint32_t any_ch_nz,
                                            uint32_t *cached_gy0,
                                            uint32_t *cached_gy1)
{
    return still_s3_hdf_one_row_slice(ctx, y, y_ptr, c_ptr, y10_ptr, c10_ptr,
                                      0U, ctx->width, cmode, use_vperm,
                                      any_ch_nz, cached_gy0, cached_gy1);
}

static XM6_MINSIZE void run_still_stage3(const StillRunCtx *ctx)
{
    Xm6StillV2IdmWs *idm = ctx->idm;
    const HdfDmaCtx *dma = ctx->dma;
    uint32_t width    = ctx->width, height = ctx->height;
    uint32_t is_nv12  = ctx->is_nv12, is_10bit = ctx->is_10bit, mono = ctx->mono;
    (void)is_10bit;
    uint32_t gw      = ctx->pyr.gw;
    uint32_t y_start = ctx->s3_row_start;
    uint32_t y_end   = ctx->s3_row_end;
    uint32_t sy_orig = ctx->src_row_origin;
    uint32_t dy_orig = ctx->dst_row_origin;
    uint32_t sc_orig = is_nv12 ? (sy_orig >> 1) : sy_orig;
    uint32_t dc_orig = is_nv12 ? (dy_orig >> 1) : dy_orig;
#define S3_SY_BASE (ctx->in->src.plane_addr[0])
#define S3_SC_BASE (ctx->in->src.plane_addr[1])
#define S3_DY_BASE (ctx->out->plane_addr[0])
#define S3_DC_BASE (ctx->out->plane_addr[1])
#define S3_SY_ST   ((uint32_t)ctx->in->src.stride[0])
#define S3_SC_ST   ((uint32_t)ctx->in->src.stride[1])
#define S3_DY_ST   ((uint32_t)ctx->out->stride[0])
#define S3_DC_ST   ((uint32_t)ctx->out->stride[1])
    uint32_t in_place = ctx->buf_shifted
        ? (uint32_t)ctx->explicit_in_place
        : ((S3_DY_BASE == S3_SY_BASE && S3_DY_ST == S3_SY_ST &&
            (mono || (S3_DC_BASE == S3_SC_BASE && S3_DC_ST == S3_SC_ST))) ? 1U : 0U);

    uint32_t use_vperm = still_build_upsample_map_q15(width, gw, idm->s3.gx_arr, idm->s3.fx15_arr,
                                                      idm->s3.gx_blk, idm->s3.gx_rel);

    uint32_t cached_gy0 = 0xFFFFFFFFU;
    uint32_t cached_gy1 = 0xFFFFFFFFU;
    uint32_t copy_c_mono = (mono && !in_place && S3_DC_BASE != 0U && S3_SC_BASE != 0U) ? 1U : 0U;
    uint32_t any_ch_nz = (ctx->ch_nz[0] || (!mono && (ctx->ch_nz[1] || ctx->ch_nz[2]))) ? 1U : 0U;

    if (ctx->is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        uint32_t n3 = xm6_udiv32(width + 2U, 3U) * 3U;
        NikonDmaDesc d_r10, d_w10;
        nikon_dma_prep_1d_mode(&d_r10, NIKON_DMA_CH_READ,  n3, NIKON_DMA_DIR_E2I, NIKON_DMA_MODE_10B);
        nikon_dma_prep_1d_mode(&d_w10, NIKON_DMA_CH_WRITE, n3, NIKON_DMA_DIR_I2E, NIKON_DMA_MODE_10B);
        uint16_t *y10_ring[2] = {
            (uint16_t *)(void *)idm->s3.y_strip[0][0],
            (uint16_t *)(void *)idm->s3.y_strip[1][0]
        };
        uint16_t *c10_ptr = (uint16_t *)(void *)idm->s3.c_strip[0][0];
        uint8_t  *c8_ptr  = idm->s3.c_strip[1][0];
        uint8_t  *y8_ptr  = idm->s3.c_strip[1][1];
        uint32_t rx_tok[2]    = { 0U, 0U };
        uint32_t y_tx_tok[2]  = { 0U, 0U };
        uint32_t y_tx_pend[2] = { 0U, 0U };
        uint32_t c_tx_tok     = 0U;
        uint32_t c_tx_pend    = 0U;
        if (y_start < y_end) {
            uint64_t sy0 = S3_SY_BASE + (uint64_t)(y_start - sy_orig) * S3_SY_ST;
            if (!mono || copy_c_mono) {
                uint32_t cy0 = y_start >> 1;
                nikon_dma_desc_r_nosync(y10_ring[0], sy0, &d_r10);
                rx_tok[0] = nikon_dma_desc_r_async(c10_ptr, S3_SC_BASE + (uint64_t)(cy0 - sc_orig) * S3_SC_ST, &d_r10);
            } else {
                rx_tok[0] = nikon_dma_desc_r_async(y10_ring[0], sy0, &d_r10);
            }
        }
        for (uint32_t y_strip = y_start; y_strip < y_end; y_strip += 2U) {
            uint32_t strip_h = (y_strip + 2U <= y_end) ? 2U : 1U;
            uint32_t cy      = y_strip >> 1;
            uint32_t c_mod   = 0U;
            if (y_strip > y_start && (!mono || copy_c_mono)) {
                if (c_tx_pend) {
                    nikon_dma_wait(NIKON_DMA_CH_WRITE, c_tx_tok);
                    c_tx_pend = 0U;
                }
                uint32_t rx_c = nikon_dma_desc_r_async(c10_ptr, S3_SC_BASE + (uint64_t)(cy - sc_orig) * S3_SC_ST, &d_r10);
                nikon_dma_wait(NIKON_DMA_CH_READ, rx_tok[0]);
                nikon_dma_wait(NIKON_DMA_CH_READ, rx_c);
            } else {
                nikon_dma_wait(NIKON_DMA_CH_READ, rx_tok[0]);
            }
            if (strip_h == 2U) {
                if (y_tx_pend[1]) {
                    nikon_dma_wait(NIKON_DMA_CH_WRITE, y_tx_tok[1]);
                    y_tx_pend[1] = 0U;
                }
                rx_tok[1] = nikon_dma_desc_r_async(y10_ring[1], S3_SY_BASE + (uint64_t)(y_strip + 1U - sy_orig) * S3_SY_ST, &d_r10);
            }
            if (!mono || copy_c_mono) {
                zf_xm6_u10_to_u8_row(c10_ptr, c8_ptr, width);
            }
            for (uint32_t dy = 0U; dy < strip_h; ++dy) {
                uint32_t y = y_strip + dy;
                if (dy == 1U) {
                    nikon_dma_wait(NIKON_DMA_CH_READ, rx_tok[1]);
                    if (y_strip + 2U < y_end) {
                        if (y_tx_pend[0]) {
                            nikon_dma_wait(NIKON_DMA_CH_WRITE, y_tx_tok[0]);
                            y_tx_pend[0] = 0U;
                        }
                        rx_tok[0] = nikon_dma_desc_r_async(y10_ring[0], S3_SY_BASE + (uint64_t)(y_strip + 2U - sy_orig) * S3_SY_ST, &d_r10);
                    }
                }
                uint32_t cmode = ((y & 1U) == 0U)
                    ? ((y + 1U < height) ? HDF_CHROMA_420_EVEN : HDF_CHROMA_422_DIRECT)
                    : HDF_CHROMA_420_ODD;
                zf_xm6_u10_to_u8_row(y10_ring[dy], y8_ptr, width);
                uint32_t mod = still_s3_hdf_one_row(ctx, y, y8_ptr, c8_ptr, y10_ring[dy], c10_ptr,
                                                    cmode, use_vperm, any_ch_nz, &cached_gy0, &cached_gy1);
                if (!in_place || mod) {
                    y_tx_tok[dy]  = nikon_dma_desc_w_async(S3_DY_BASE + (uint64_t)(y - dy_orig) * S3_DY_ST, y10_ring[dy], &d_w10);
                    y_tx_pend[dy] = 1U;
                }
                if (!mono && mod && cmode != HDF_CHROMA_420_EVEN) {
                    c_mod = 1U;
                }
            }
            if ((!mono && (!in_place || c_mod)) || copy_c_mono) {
                c_tx_tok  = nikon_dma_desc_w_async(S3_DC_BASE + (uint64_t)(cy - dc_orig) * S3_DC_ST, c10_ptr, &d_w10);
                c_tx_pend = 1U;
            }
        }
        if (y_tx_pend[0]) nikon_dma_wait(NIKON_DMA_CH_WRITE, y_tx_tok[0]);
        if (y_tx_pend[1]) nikon_dma_wait(NIKON_DMA_CH_WRITE, y_tx_tok[1]);
        if (c_tx_pend)    nikon_dma_wait(NIKON_DMA_CH_WRITE, c_tx_tok);
#else
        uint16_t *y10_ptr = (uint16_t *)(void *)idm->s3.y_strip[0][0];
        uint8_t  *y8_ptr  = idm->s3.y_strip[1][0];
        uint16_t *c10_ptr = (uint16_t *)(void *)idm->s3.c_strip[0][0];
        uint8_t  *c8_ptr  = idm->s3.c_strip[1][0];
        for (uint32_t y_strip = y_start; y_strip < y_end; y_strip += 2U) {
            uint32_t strip_h = (y_strip + 2U <= y_end) ? 2U : 1U;
            uint32_t cy      = y_strip >> 1;
            uint32_t c_mod   = 0U;
            if (!mono || copy_c_mono) {
                hdf_dma_1d_r_u10(dma, c10_ptr, S3_SC_BASE + (uint64_t)(cy - sc_orig) * S3_SC_ST, width);
                zf_xm6_u10_to_u8_row(c10_ptr, c8_ptr, width);
            }
            for (uint32_t dy = 0U; dy < strip_h; ++dy) {
                uint32_t y = y_strip + dy;
                uint32_t cmode = ((y & 1U) == 0U)
                    ? ((y + 1U < height) ? HDF_CHROMA_420_EVEN : HDF_CHROMA_422_DIRECT)
                    : HDF_CHROMA_420_ODD;
                hdf_dma_1d_r_u10(dma, y10_ptr, S3_SY_BASE + (uint64_t)(y - sy_orig) * S3_SY_ST, width);
                zf_xm6_u10_to_u8_row(y10_ptr, y8_ptr, width);
                uint32_t mod = still_s3_hdf_one_row(ctx, y, y8_ptr, c8_ptr, y10_ptr, c10_ptr,
                                                    cmode, use_vperm, any_ch_nz, &cached_gy0, &cached_gy1);
                if (!in_place || mod) {
                    hdf_dma_1d_w_u10(dma, S3_DY_BASE + (uint64_t)(y - dy_orig) * S3_DY_ST, y10_ptr, width);
                }
                if (!mono && mod && cmode != HDF_CHROMA_420_EVEN) {
                    c_mod = 1U;
                }
            }
            if ((!mono && (!in_place || c_mod)) || copy_c_mono) {
                hdf_dma_1d_w_u10(dma, S3_DC_BASE + (uint64_t)(cy - dc_orig) * S3_DC_ST, c10_ptr, width);
            }
        }
#endif
        return;
    }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    uint32_t s3_rx_tok[2] = { 0U, 0U };
    uint32_t s3_tx_tok[2] = { 0U, 0U };
    uint32_t s3_tx_pend[2] = { 0U, 0U };
    if (y_start < y_end) {
        uint32_t sh0 = (y_start + 2U <= y_end) ? 2U : 1U;
        uint32_t cr0 = is_nv12 ? 1U : sh0;
        uint32_t cy0 = is_nv12 ? (y_start >> 1) : y_start;
        if (!mono || copy_c_mono) {
            nikon_dma_2d_r_nosync(idm->s3.y_strip[0][0], Z8_XM6_HDF_MAX_WIDTH,
                                  S3_SY_BASE + (uint64_t)(y_start - sy_orig) * S3_SY_ST, S3_SY_ST, width, sh0);
            s3_rx_tok[0] = nikon_dma_2d_r_async(idm->s3.c_strip[0][0], Z8_XM6_HDF_MAX_WIDTH,
                                                S3_SC_BASE + (uint64_t)(cy0 - sc_orig) * S3_SC_ST, S3_SC_ST, width, cr0);
        } else {
            s3_rx_tok[0] = nikon_dma_2d_r_async(idm->s3.y_strip[0][0], Z8_XM6_HDF_MAX_WIDTH,
                                                S3_SY_BASE + (uint64_t)(y_start - sy_orig) * S3_SY_ST, S3_SY_ST, width, sh0);
        }
    }
#endif

    for (uint32_t y_strip = y_start; y_strip < y_end; y_strip += 2U) {
        uint32_t strip_h         = (y_strip + 2U <= y_end) ? 2U : 1U;
        uint32_t bank            = ((y_strip - y_start) >> 1) & 1U;
        uint32_t c_rows_in_strip = is_nv12 ? 1U : strip_h;
        uint32_t cy_strip        = is_nv12 ? (y_strip >> 1) : y_strip;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        nikon_dma_wait(NIKON_DMA_CH_READ, s3_rx_tok[bank]);
        if (y_strip + 2U < y_end) {
            uint32_t nb  = bank ^ 1U;
            uint32_t nys = y_strip + 2U;
            uint32_t nsh = (nys + 2U <= y_end) ? 2U : 1U;
            uint32_t ncr = is_nv12 ? 1U : nsh;
            uint32_t ncy = is_nv12 ? (nys >> 1) : nys;
            if (s3_tx_pend[nb]) {
                nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[nb]);
                s3_tx_pend[nb] = 0U;
            }
            if (!mono || copy_c_mono) {
                nikon_dma_2d_r_nosync(idm->s3.y_strip[nb][0], Z8_XM6_HDF_MAX_WIDTH,
                                      S3_SY_BASE + (uint64_t)(nys - sy_orig) * S3_SY_ST, S3_SY_ST, width, nsh);
                s3_rx_tok[nb] = nikon_dma_2d_r_async(idm->s3.c_strip[nb][0], Z8_XM6_HDF_MAX_WIDTH,
                                                     S3_SC_BASE + (uint64_t)(ncy - sc_orig) * S3_SC_ST, S3_SC_ST, width, ncr);
            } else {
                s3_rx_tok[nb] = nikon_dma_2d_r_async(idm->s3.y_strip[nb][0], Z8_XM6_HDF_MAX_WIDTH,
                                                     S3_SY_BASE + (uint64_t)(nys - sy_orig) * S3_SY_ST, S3_SY_ST, width, nsh);
            }
        }
#else
        hdf_dma_2d_r(dma, idm->s3.y_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH,
                     S3_SY_BASE + (uint64_t)(y_strip - sy_orig) * S3_SY_ST, S3_SY_ST, width, strip_h);
        if (!mono || copy_c_mono) {
            hdf_dma_2d_r(dma, idm->s3.c_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH,
                         S3_SC_BASE + (uint64_t)(cy_strip - sc_orig) * S3_SC_ST, S3_SC_ST, width, c_rows_in_strip);
        }
#endif

        uint32_t y_mod_bits = 0U;
        uint32_t c_mod_bits = 0U;

        for (uint32_t dy = 0U; dy < strip_h; ++dy) {
            uint32_t y = y_strip + dy;
            uint32_t cmode = HDF_CHROMA_422_DIRECT;
            if (is_nv12) {
                if ((y & 1U) == 0U) {
                    cmode = (y + 1U < height) ? HDF_CHROMA_420_EVEN : HDF_CHROMA_422_DIRECT;
                } else {
                    cmode = HDF_CHROMA_420_ODD;
                }
            }

            uint8_t *y_ptr = idm->s3.y_strip[bank][dy];
            uint8_t *c_ptr = idm->s3.c_strip[bank][is_nv12 ? 0U : dy];

            uint32_t mod = still_s3_hdf_one_row(ctx, y, y_ptr, c_ptr, NULL, NULL, cmode, use_vperm,
                                                any_ch_nz, &cached_gy0, &cached_gy1);
            if (mod) y_mod_bits |= (1U << dy);
            if (!mono && mod) {
                if (is_nv12) {
                    if (cmode != HDF_CHROMA_420_EVEN) c_mod_bits |= 1U;
                } else {
                    c_mod_bits |= (1U << dy);
                }
            }
        }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        {
            uint32_t kicked = 0U, last_tok = 0U;
            if (!in_place || (strip_h == 2U && y_mod_bits == 3U)) {
                last_tok = nikon_dma_2d_w_async(S3_DY_BASE + (uint64_t)(y_strip - dy_orig) * S3_DY_ST, S3_DY_ST,
                                                idm->s3.y_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH, width, strip_h);
                kicked = 1U;
            } else {
                for (uint32_t dy = 0U; dy < strip_h; ++dy) {
                    if (y_mod_bits & (1U << dy)) {
                        last_tok = nikon_dma_1d_w_async(S3_DY_BASE + (uint64_t)(y_strip + dy - dy_orig) * S3_DY_ST,
                                                        idm->s3.y_strip[bank][dy], width);
                        kicked = 1U;
                    }
                }
            }
            if (!mono) {
                if (is_nv12) {
                    if (!in_place || (c_mod_bits & 1U)) {
                        last_tok = nikon_dma_1d_w_async(S3_DC_BASE + (uint64_t)(cy_strip - dc_orig) * S3_DC_ST,
                                                        idm->s3.c_strip[bank][0], width);
                        kicked = 1U;
                    }
                } else if (!in_place || (strip_h == 2U && c_mod_bits == 3U)) {
                    last_tok = nikon_dma_2d_w_async(S3_DC_BASE + (uint64_t)(y_strip - dc_orig) * S3_DC_ST, S3_DC_ST,
                                                    idm->s3.c_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH, width, strip_h);
                    kicked = 1U;
                } else {
                    for (uint32_t dy = 0U; dy < strip_h; ++dy) {
                        if (c_mod_bits & (1U << dy)) {
                            last_tok = nikon_dma_1d_w_async(S3_DC_BASE + (uint64_t)(y_strip + dy - dc_orig) * S3_DC_ST,
                                                            idm->s3.c_strip[bank][dy], width);
                            kicked = 1U;
                        }
                    }
                }
            } else if (copy_c_mono) {
                last_tok = nikon_dma_2d_w_async(S3_DC_BASE + (uint64_t)(cy_strip - dc_orig) * S3_DC_ST, S3_DC_ST,
                                                idm->s3.c_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH, width, c_rows_in_strip);
                kicked = 1U;
            }
            if (kicked) {
                s3_tx_tok[bank]  = last_tok;
                s3_tx_pend[bank] = 1U;
            }
        }
#else
        {
            if (!in_place || (strip_h == 2U && y_mod_bits == 3U)) {
                hdf_dma_2d_w(dma, S3_DY_BASE + (uint64_t)(y_strip - dy_orig) * S3_DY_ST, S3_DY_ST,
                             idm->s3.y_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH, width, strip_h);
            } else {
                for (uint32_t dy = 0U; dy < strip_h; ++dy) {
                    if (y_mod_bits & (1U << dy)) {
                        hdf_dma_1d_w(dma, S3_DY_BASE + (uint64_t)(y_strip + dy - dy_orig) * S3_DY_ST,
                                     idm->s3.y_strip[bank][dy], width);
                    }
                }
            }
            if (!mono) {
                if (is_nv12) {
                    if (!in_place || (c_mod_bits & 1U)) {
                        hdf_dma_1d_w(dma, S3_DC_BASE + (uint64_t)(cy_strip - dc_orig) * S3_DC_ST,
                                     idm->s3.c_strip[bank][0], width);
                    }
                } else if (!in_place || (strip_h == 2U && c_mod_bits == 3U)) {
                    hdf_dma_2d_w(dma, S3_DC_BASE + (uint64_t)(y_strip - dc_orig) * S3_DC_ST, S3_DC_ST,
                                 idm->s3.c_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH, width, strip_h);
                } else {
                    for (uint32_t dy = 0U; dy < strip_h; ++dy) {
                        if (c_mod_bits & (1U << dy)) {
                            hdf_dma_1d_w(dma, S3_DC_BASE + (uint64_t)(y_strip + dy - dc_orig) * S3_DC_ST,
                                         idm->s3.c_strip[bank][dy], width);
                        }
                    }
                }
            } else if (copy_c_mono) {
                hdf_dma_2d_w(dma, S3_DC_BASE + (uint64_t)(cy_strip - dc_orig) * S3_DC_ST, S3_DC_ST,
                             idm->s3.c_strip[bank][0], Z8_XM6_HDF_MAX_WIDTH, width, c_rows_in_strip);
            }
        }
#endif
    }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    if (s3_tx_pend[0]) nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[0]);
    if (s3_tx_pend[1]) nikon_dma_wait(NIKON_DMA_CH_WRITE, s3_tx_tok[1]);
#endif
#undef S3_SY_BASE
#undef S3_SC_BASE
#undef S3_DY_BASE
#undef S3_DC_BASE
#undef S3_SY_ST
#undef S3_SC_ST
#undef S3_DY_ST
#undef S3_DC_ST
}

/* ============================================================================
 * STILL Stage 3 Single-Pass Fused HDF + Zf Grain (blur == 0 or blur == 3)
 * Reuses Slot 39/40 VPU micro-kernels (zf_xm6_*) for ZERO duplicate kernel code
 * and 100% 0-diff vs sequential Slot 41 -> Slot 39 while saving 90 MB DRAM I/O!
 * ============================================================================ */

typedef struct {
    int      sharp;
    int      std_tone;
    int      gm_s127;
    int      gm_s511;
    int      gm_s16k;
    int      fast_idx;
    uint32_t M;
    uint32_t P;
    uint32_t S;
    uint32_t period;
} StillFusedGrainCfg;

static XM6_NOINLINE XM6_MINSIZE void still_grain_read_aligned16(const HdfDmaCtx *dma,
                                                   void *dst_idm,
                                                   uint64_t ext_src_addr,
                                                   uint32_t bytes,
                                                   uint8_t *staging_idm)
{
    if (!bytes) return;
    uint64_t src_aligned = ext_src_addr & ~UINT64_C(15);
    uint32_t lead        = (uint32_t)(ext_src_addr & UINT64_C(15));
    uint32_t len_aligned = (lead + bytes + 15U) & ~15U;
    hdf_dma_1d_r(dma, staging_idm, src_aligned, len_aligned);
    xm6_vpu_memcpy(dst_idm, staging_idm + lead, bytes);
}

static XM6_NOINLINE XM6_MINSIZE void still_grain_fill_x_idx(uint8_t *dst, uint32_t x_start, uint32_t len,
                                               uint32_t M, uint32_t P, uint32_t S)
{
    XM6_NO_VEC_UNROLL
    for (uint32_t i = 0U; i < len; ++i) {
        uint32_t k = x_start + i;
        uint32_t q = xm6_udiv32(k, P);
        uint32_t r = k - q * P;
        dst[i] = (uint8_t)xm6_umod32(q * S + r, M);
    }
}

static XM6_NOINLINE XM6_MINSIZE void still_s3_grain_prepare(const StillRunCtx *ctx, StillFusedGrainCfg *gc)
{
    Xm6StillV2IdmWs *idm         = ctx->idm;
    const Z8Xm6StillSubParam *sp = ctx->sub;
    const HdfDmaCtx *dma         = ctx->dma;

    uint32_t M = sp->map_dim;
    uint32_t P = sp->tile_period;
    uint32_t S = sp->tile_step;
    uint32_t elems = M * M;
    uint32_t map_bytes = elems * 2U;
    int32_t w = (int32_t)sp->map_blend_weight;
    int32_t w_inv = 16 - w;
    int32_t max_abs = 0;
    unsigned sh = ctx->is_10bit ? 2U : 4U;
    uint8_t *staging = idm->s3.y_strip[0][0]; /* 16,512 B contiguous across y_strip[0][0..1] */

    if (sp->mapB_addr == 0ULL) {
        still_grain_read_aligned16(dma, idm->s3.grain_map, sp->mapA_addr, map_bytes, staging);
        XM6_NO_VEC_UNROLL
        for (uint32_t i = 0U; i < elems; ++i) {
            int16_t s = (int16_t)ashr_s32(w * (int32_t)idm->s3.grain_map[i], sh);
            idm->s3.grain_map[i] = s;
            int32_t ab = (s < 0) ? -(int32_t)s : (int32_t)s;
            if (ab > max_abs) max_abs = ab;
        }
    } else {
        uint32_t chunk_elems = 4096U;
        int16_t *tmp_a = (int16_t *)(void *)idm->s3.y_strip[1][0];
        int16_t *tmp_b = (int16_t *)(void *)idm->s3.c_strip[1][0];
        for (uint32_t off = 0U; off < elems; off += chunk_elems) {
            uint32_t cnt = elems - off;
            if (cnt > chunk_elems) cnt = chunk_elems;
            still_grain_read_aligned16(dma, tmp_a, sp->mapA_addr + (uint64_t)off * 2U, cnt * 2U, staging);
            still_grain_read_aligned16(dma, tmp_b, sp->mapB_addr + (uint64_t)off * 2U, cnt * 2U, staging);
            XM6_NO_VEC_UNROLL
            for (uint32_t j = 0U; j < cnt; ++j) {
                int16_t s = (int16_t)ashr_s32(w * (int32_t)tmp_a[j] + w_inv * (int32_t)tmp_b[j], sh);
                idm->s3.grain_map[off + j] = s;
                int32_t ab = (s < 0) ? -(int32_t)s : (int32_t)s;
                if (ab > max_abs) max_abs = ab;
            }
        }
    }

    uint32_t period = M * P;
    uint32_t fill_n = (period <= HDF_STILL_GRAIN_IDX_LEN) ? period : HDF_STILL_GRAIN_IDX_LEN;
    uint32_t s_mod = xm6_umod32(S, M);
    uint32_t base = 0U, p_cnt = 0U;
    XM6_NO_VEC_UNROLL
    for (uint32_t k = 0U; k < fill_n; ++k) {
        uint32_t v = base + p_cnt;
        XM6_NO_VEC_UNROLL
        while (v >= M) v -= M;
        idm->s3.g_idx_lut[k] = (uint8_t)v;
        if (++p_cnt == P) {
            p_cnt = 0U;
            base += s_mod;
            if (base >= M) base -= M;
        }
    }
    if (period <= HDF_STILL_GRAIN_IDX_LEN) {
        XM6_NO_VEC_UNROLL
        for (uint32_t k = period; k < HDF_STILL_GRAIN_IDX_LEN; ++k) {
            idm->s3.g_idx_lut[k] = idm->s3.g_idx_lut[k - period];
        }
    }

    uint32_t k_lo = sp->tone_knee_lo;
    uint32_t k_hi = sp->tone_knee_hi;
    XM6_NO_VEC_UNROLL
    for (uint32_t yv = 0U; yv < 256U; ++yv) {
        uint32_t t = 64U;
        if (k_lo > 0U && yv < k_lo) t = xm6_udiv32(yv << 6, k_lo);
        if (k_hi < 255U && yv > k_hi) t = xm6_udiv32((255U - yv) << 6, 255U - k_hi);
        idm->s3.g_tone_lut[yv] = (uint8_t)t;
    }

    gc->sharp    = (ctx->is_10bit || (sp->z8_mode_flags & 1U)) ? 1 : 0;
    gc->std_tone = (k_lo == 32U && k_hi == 223U) ? 1 : 0;
    gc->gm_s127  = ctx->is_10bit ? 0 : ((max_abs <= 127) ? 1 : 0);
    gc->gm_s511  = (max_abs <= 511) ? 1 : 0;
    gc->gm_s16k  = (max_abs <= 16383) ? 1 : 0;
    gc->M        = M;
    gc->P        = P;
    gc->S        = S;
    gc->period   = period;
    gc->fast_idx = (period <= HDF_STILL_GRAIN_IDX_LEN &&
                    period + HDF_STILL_GRAIN_TILE_W + 16U <= HDF_STILL_GRAIN_IDX_LEN) ? 1 : 0;
}

static inline uint32_t still_xorshift32_step(uint32_t s)
{
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

typedef struct {
    Xm6StillV2IdmWs          *idm;
    const HdfDmaCtx          *dma;
    const StillFusedGrainCfg *gc;
    uint64_t                  dy_base;
    uint32_t                  dy_st;
    uint32_t                  dy_orig;
    uint32_t                  height;
    uint32_t                  x0;
    uint32_t                  strip_w;
    uint32_t                  r2;
    uint32_t                  p2_out_y;
    uint32_t                  row_end;
    uint32_t                  p2_in_last;
    uint32_t                  out_buf_idx;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    uint32_t                  out_pend;
    uint32_t                  out_tok;
    NikonDmaDesc              out_desc;
#endif
} StillFusedS2State;

static XM6_NOINLINE XM6_MINSIZE void still_s3_fused_pump_stage2(StillFusedS2State *s2, uint32_t p2_in_y)
{
    Xm6StillV2IdmWs *idm = s2->idm;
    const StillFusedGrainCfg *gc = s2->gc;
    uint32_t h = s2->height;
    uint32_t r2 = s2->r2;
    uint32_t off2 = HDF_STILL_GRAIN_ROW_PAD;
    uint32_t w = s2->strip_w;

    while (s2->p2_out_y < s2->row_end &&
           (p2_in_y == s2->p2_in_last || s2->p2_out_y + r2 <= p2_in_y)) {
        uint32_t oy = s2->p2_out_y;
        uint8_t *out_line = idm->s3.fg.out_y[s2->out_buf_idx];

        uint32_t i_m2 = still_mod5(still_reflect101((int32_t)oy - 2, h));
        uint32_t i_m1 = still_mod5(still_reflect101((int32_t)oy - 1, h));
        uint32_t i_0  = still_mod5(oy);
        uint32_t i_p1 = still_mod5(still_reflect101((int32_t)oy + 1, h));
        uint32_t i_p2 = still_mod5(still_reflect101((int32_t)oy + 2, h));

        if (!gc->sharp) {
            if (r2 == 1U) {
                zf_xm6_blur3_u8_row(idm->s3.fg1.ring2.u8[i_m1] + off2,
                                    idm->s3.fg1.ring2.u8[i_0]  + off2,
                                    idm->s3.fg1.ring2.u8[i_p1] + off2, out_line, w);
            } else {
                zf_xm6_blur5_u8_row(idm->s3.fg1.ring2.u8[i_m2] + off2,
                                    idm->s3.fg1.ring2.u8[i_m1] + off2,
                                    idm->s3.fg1.ring2.u8[i_0]  + off2,
                                    idm->s3.fg1.ring2.u8[i_p1] + off2,
                                    idm->s3.fg1.ring2.u8[i_p2] + off2, out_line, w);
            }
        } else {
            const uint8_t *orig_y = idm->s3.fg.hy_ring[oy & 7U];
            if (gc->gm_s127) {
                if (r2 == 1U) {
                    zf_xm6_blur3_s8_row(idm->s3.fg1.ring2.s8[i_m1] + off2,
                                        idm->s3.fg1.ring2.s8[i_0]  + off2,
                                        idm->s3.fg1.ring2.s8[i_p1] + off2,
                                        idm->s3.g_stage_out.s8, w);
                } else {
                    zf_xm6_blur5_s8_row(idm->s3.fg1.ring2.s8[i_m2] + off2,
                                        idm->s3.fg1.ring2.s8[i_m1] + off2,
                                        idm->s3.fg1.ring2.s8[i_0]  + off2,
                                        idm->s3.fg1.ring2.s8[i_p1] + off2,
                                        idm->s3.fg1.ring2.s8[i_p2] + off2,
                                        idm->s3.g_stage_out.s8, w);
                }
                zf_xm6_add_delta_s8_u8_row(orig_y, idm->s3.g_stage_out.s8, out_line, w);
            } else {
                if (r2 == 1U) {
                    zf_xm6_blur3_s16_row(idm->s3.fg1.ring2.s16[i_m1] + off2,
                                         idm->s3.fg1.ring2.s16[i_0]  + off2,
                                         idm->s3.fg1.ring2.s16[i_p1] + off2,
                                         idm->s3.g_stage_out.s16, w, gc->gm_s511, gc->gm_s16k);
                } else {
                    zf_xm6_blur5_s16_row(idm->s3.fg1.ring2.s16[i_m2] + off2,
                                         idm->s3.fg1.ring2.s16[i_m1] + off2,
                                         idm->s3.fg1.ring2.s16[i_0]  + off2,
                                         idm->s3.fg1.ring2.s16[i_p1] + off2,
                                         idm->s3.fg1.ring2.s16[i_p2] + off2,
                                         idm->s3.g_stage_out.s16, w, gc->gm_s16k);
                }
                zf_xm6_add_delta_s16_u8_row(orig_y, idm->s3.g_stage_out.s16, out_line, w);
            }
        }

        uint64_t dst_addr = s2->dy_base + (uint64_t)(oy - s2->dy_orig) * s2->dy_st + s2->x0;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (s2->out_pend) {
            nikon_dma_wait(NIKON_DMA_CH_WRITE, s2->out_tok);
        }
        s2->out_tok     = nikon_dma_desc_w_async(dst_addr, out_line, &s2->out_desc);
        s2->out_pend    = 1U;
        s2->out_buf_idx ^= 1U;
#else
        hdf_dma_1d_w(s2->dma, dst_addr, out_line, w);
#endif
        s2->p2_out_y++;
    }
}

static XM6_MINSIZE void run_still_stage3_fused_grain(const StillRunCtx *ctx)
{
    Xm6StillV2IdmWs *idm         = ctx->idm;
    const HdfDmaCtx *dma         = ctx->dma;
    const Z8Xm6StillSubParam *sp = ctx->sub;
    uint32_t width    = ctx->width, height = ctx->height;
    uint32_t is_nv12  = ctx->is_nv12, is_10bit = ctx->is_10bit, mono = ctx->mono;
    (void)is_10bit;
    uint32_t gw      = ctx->pyr.gw;
    uint32_t y_start = ctx->s3_row_start;
    uint32_t y_end   = ctx->s3_row_end;
    uint32_t sy_orig = ctx->src_row_origin;
    uint32_t dy_orig = ctx->dst_row_origin;
    uint32_t sc_orig = is_nv12 ? (sy_orig >> 1) : sy_orig;
    uint32_t dc_orig = is_nv12 ? (dy_orig >> 1) : dy_orig;
    uint32_t blur    = sp->blur_kernel_size;
    uint64_t sy_base = ctx->in->src.plane_addr[0];
    uint64_t sc_base = ctx->in->src.plane_addr[1];
    uint64_t dy_base = ctx->out->plane_addr[0];
    uint64_t dc_base = ctx->out->plane_addr[1];
    uint32_t sy_st   = (uint32_t)ctx->in->src.stride[0];
    uint32_t sc_st   = (uint32_t)ctx->in->src.stride[1];
    uint32_t dy_st   = (uint32_t)ctx->out->stride[0];
    uint32_t dc_st   = (uint32_t)ctx->out->stride[1];
    uint32_t in_place = ctx->buf_shifted
        ? (uint32_t)ctx->explicit_in_place
        : ((dy_base == sy_base && dy_st == sy_st &&
            (mono || (dc_base == sc_base && dc_st == sc_st))) ? 1U : 0U);
    uint32_t copy_c_mono = (mono && !in_place && dc_base != 0ULL && sc_base != 0ULL) ? 1U : 0U;
    uint32_t any_ch_nz = (ctx->ch_nz[0] || (!mono && (ctx->ch_nz[1] || ctx->ch_nz[2]))) ? 1U : 0U;

    StillFusedGrainCfg gc;
    still_s3_grain_prepare(ctx, &gc);
    uint32_t use_vperm = still_build_upsample_map_q15(width, gw, idm->s3.gx_arr, idm->s3.fx15_arr,
                                                      idm->s3.gx_blk, idm->s3.gx_rel);
    uint32_t cached_gy0 = 0xFFFFFFFFU;
    uint32_t cached_gy1 = 0xFFFFFFFFU;

    uint32_t seed0 = (sp->prng_seed == 0U) ? UINT32_C(0x12345678) : sp->prng_seed;
    uint32_t b32   = (width + 31U) >> 5;
    uint8_t *y_buf_base = idm->s3.y_strip[0][0];
    uint8_t *c_buf_base = idm->s3.c_strip[0][0];
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    NikonDmaDesc d_r10, d_w10;
    if (is_10bit) {
        uint32_t n3 = xm6_udiv32(width + 2U, 3U) * 3U;
        nikon_dma_prep_1d_mode(&d_r10, NIKON_DMA_CH_READ,  n3, NIKON_DMA_DIR_E2I, NIKON_DMA_MODE_10B);
        nikon_dma_prep_1d_mode(&d_w10, NIKON_DMA_CH_WRITE, n3, NIKON_DMA_DIR_I2E, NIKON_DMA_MODE_10B);
    }
#endif

    if (blur == 0U) {
        uint32_t s_row = seed0;
        if (y_start > 0U) {
            zf_xm6_build_xorshift_jump_matrix(b32 * y_start, idm->s3.g_seed_jump, idm->s3.g_gf2_a, idm->s3.g_gf2_b);
            s_row = zf_xm6_gf2_mat_vec(idm->s3.g_seed_jump, seed0);
        }
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        uint32_t b0_c_tok = 0U, b0_c_pend = 0U;
#endif
        for (uint32_t y = y_start; y < y_end; ++y) {
            uint16_t *y10_ptr = is_10bit ? (uint16_t *)(void *)idm->s3.y_strip[0][0] : NULL;
            uint16_t *c10_ptr = is_10bit ? (uint16_t *)(void *)idm->s3.c_strip[0][0] : NULL;
            uint8_t  *y_ptr   = is_10bit ? idm->s3.y_strip[1][0] : y_buf_base;
            uint8_t  *c_ptr   = is_10bit ? idm->s3.c_strip[1][0] : c_buf_base;
            uint32_t cy       = is_nv12 ? (y >> 1) : y;
            if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                if ((!mono || copy_c_mono) && ((y & 1U) == 0U || y == y_start)) {
                    if (b0_c_pend) { nikon_dma_wait(NIKON_DMA_CH_WRITE, b0_c_tok); b0_c_pend = 0U; }
                    nikon_dma_desc_r_nosync(y10_ptr, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                    uint32_t t10 = nikon_dma_desc_r_async(c10_ptr, sc_base + (uint64_t)(cy - sc_orig) * sc_st, &d_r10);
                    nikon_dma_wait(NIKON_DMA_CH_READ, t10);
                    zf_xm6_u10_to_u8_row(y10_ptr, y_ptr, width);
                    zf_xm6_u10_to_u8_row(c10_ptr, c_ptr, width);
                } else {
                    nikon_dma_desc_r_sync(y10_ptr, sy_base + (uint64_t)(y - sy_orig) * sy_st, &d_r10);
                    zf_xm6_u10_to_u8_row(y10_ptr, y_ptr, width);
                }
#else
                hdf_dma_1d_r_u10(dma, y10_ptr, sy_base + (uint64_t)(y - sy_orig) * sy_st, width);
                zf_xm6_u10_to_u8_row(y10_ptr, y_ptr, width);
                if (!mono || copy_c_mono) {
                    if ((y & 1U) == 0U || y == y_start) {
                        hdf_dma_1d_r_u10(dma, c10_ptr, sc_base + (uint64_t)(cy - sc_orig) * sc_st, width);
                        zf_xm6_u10_to_u8_row(c10_ptr, c_ptr, width);
                    }
                }
#endif
            } else {
                hdf_dma_1d_r(dma, y_ptr, sy_base + (uint64_t)(y - sy_orig) * sy_st, width);
                if (!mono || copy_c_mono) {
                    hdf_dma_1d_r(dma, c_ptr, sc_base + (uint64_t)(cy - sc_orig) * sc_st, width);
                }
            }
            uint32_t cmode = HDF_CHROMA_422_DIRECT;
            if (is_nv12) {
                if ((y & 1U) == 0U) cmode = (y + 1U < height) ? HDF_CHROMA_420_EVEN : HDF_CHROMA_422_DIRECT;
                else                cmode = HDF_CHROMA_420_ODD;
            }
            uint32_t mod = still_s3_hdf_one_row(ctx, y, y_ptr, c_ptr, y10_ptr, c10_ptr, cmode, use_vperm,
                                                any_ch_nz, &cached_gy0, &cached_gy1);
            if (!mono) {
                if (!is_nv12 || cmode != HDF_CHROMA_420_EVEN) {
                    if (!in_place || mod) {
                        uint64_t cdst = dc_base + (uint64_t)(cy - dc_orig) * dc_st;
                        if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                            b0_c_tok  = nikon_dma_desc_w_async(cdst, c10_ptr, &d_w10);
                            b0_c_pend = 1U;
#else
                            hdf_dma_1d_w_u10(dma, cdst, c10_ptr, width);
#endif
                        } else {
                            hdf_dma_1d_w(dma, cdst, c_ptr, width);
                        }
                    }
                }
            } else if (copy_c_mono && (!is_nv12 || (y & 1U) == 0U)) {
                uint64_t cdst = dc_base + (uint64_t)(cy - dc_orig) * dc_st;
                if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                    b0_c_tok  = nikon_dma_desc_w_async(cdst, c10_ptr, &d_w10);
                    b0_c_pend = 1U;
#else
                    hdf_dma_1d_w_u10(dma, cdst, c10_ptr, width);
#endif
                } else {
                    hdf_dma_1d_w(dma, cdst, c_ptr, width);
                }
            }

            uint32_t y_idx = gc.fast_idx
                ? idm->s3.g_idx_lut[xm6_umod32(y, gc.period)]
                : xm6_umod32(xm6_udiv32(y, gc.P) * gc.S + xm6_umod32(y, gc.P), gc.M);
            const int16_t *gm_row = idm->s3.grain_map + (size_t)y_idx * gc.M;
            uint8_t *out_tile = idm->s3.tile_rgb_out[0];
            for (uint32_t x = 0U; x < width; x += HDF_STILL_GRAIN_TILE_W) {
                uint32_t chunk = width - x;
                if (chunk > HDF_STILL_GRAIN_TILE_W) chunk = HDF_STILL_GRAIN_TILE_W;
                const uint8_t *x_idx_p;
                if (gc.fast_idx) {
                    x_idx_p = idm->s3.g_idx_lut + xm6_umod32(x, gc.period);
                } else {
                    still_grain_fill_x_idx(idm->s3.g_idx_lut, x, chunk, gc.M, gc.P, gc.S);
                    x_idx_p = idm->s3.g_idx_lut;
                }
                if (is_10bit) {
                    s_row = zf_xm6_apply_line_sharp_s16(y_ptr + x, idm->s3.g_stage_out.s16, gm_row, x_idx_p,
                                                        idm->s3.g_tone_lut, chunk, s_row, 0U, gc.std_tone, gc.gm_s511);
                    zf_xm6_add_delta_s16_u10_row(y10_ptr + x, idm->s3.g_stage_out.s16, y10_ptr + x, chunk);
                } else {
                    if (!gc.sharp) {
                        s_row = zf_xm6_apply_line_exact(y_ptr + x, out_tile, gm_row, x_idx_p,
                                                        idm->s3.g_tone_lut, chunk, s_row, 0U, gc.std_tone);
                    } else if (gc.gm_s127) {
                        s_row = zf_xm6_apply_line_sharp_s8(y_ptr + x, idm->s3.g_stage_out.s8, gm_row, x_idx_p,
                                                           idm->s3.g_tone_lut, chunk, s_row, 0U, gc.std_tone);
                        zf_xm6_add_delta_s8_u8_row(y_ptr + x, idm->s3.g_stage_out.s8, out_tile, chunk);
                    } else {
                        s_row = zf_xm6_apply_line_sharp_s16(y_ptr + x, idm->s3.g_stage_out.s16, gm_row, x_idx_p,
                                                            idm->s3.g_tone_lut, chunk, s_row, 0U, gc.std_tone, gc.gm_s511);
                        zf_xm6_add_delta_s16_u8_row(y_ptr + x, idm->s3.g_stage_out.s16, out_tile, chunk);
                    }
                    xm6_vpu_memcpy(y_ptr + x, out_tile, chunk);
                }
            }
            if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                nikon_dma_desc_w_sync(dy_base + (uint64_t)(y - dy_orig) * dy_st, y10_ptr, &d_w10);
#else
                hdf_dma_1d_w_u10(dma, dy_base + (uint64_t)(y - dy_orig) * dy_st, y10_ptr, width);
#endif
            } else {
                hdf_dma_1d_w(dma, dy_base + (uint64_t)(y - dy_orig) * dy_st, y_ptr, width);
            }
        }
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (b0_c_pend) nikon_dma_wait(NIKON_DMA_CH_WRITE, b0_c_tok);
#endif
        return;
    }

    /* Unified 100%-IDM column-tiled fused HDF + Zf Grain for ALL blur in {3, 5, 7, 9}
     * (Small/Medium/Large, EXACT u8 & SHARP s8/s16, NV16 & NV12, out-of-place & in-place).
     * Zero ext_ws ring DMA traffic; outer vertical banding <= 2000 rows ensures left_halo[2048][4]
     * works for ANY image height up to 8192 in both single-call and multi-strip invocation! */
    uint32_t r1 = (blur >= 7U) ? 2U : 0U;
    uint32_t r2 = (blur == 3U || blur == 7U) ? 1U : 2U;
    uint32_t r_tot = r1 + r2;
    uint32_t multi_col = (width > HDF_STILL_GRAIN_TILE_W) ? 1U : 0U;
    uint32_t cur_halo_y_end = ctx->grain_halo_y_end;
    uint32_t cur_halo_bank  = ctx->grain_halo_bank & 1U;

    for (uint32_t band_y0 = y_start; band_y0 < y_end; ) {
        uint32_t band_y1 = band_y0 + 2000U;
        if (band_y1 > y_end) band_y1 = y_end;
        if (is_nv12 && band_y1 < y_end && (band_y1 & 1U) != 0U) band_y1 -= 1U;

        uint32_t have_top_halo     = (band_y0 > 0U && cur_halo_y_end == band_y0) ? 1U : 0U;
        uint32_t in_hbank          = cur_halo_bank;
        uint32_t out_hbank         = in_hbank ^ 1U;
        uint32_t need_save_bot     = (band_y1 < height) ? 1U : 0U;
        uint32_t y_in_start        = (band_y0 > r_tot) ? (band_y0 - r_tot) : 0U;
        uint32_t y_in_end          = (band_y1 + r_tot < height) ? (band_y1 + r_tot) : height;
        uint32_t p1_start          = (band_y0 > r2) ? (band_y0 - r2) : 0U;
        uint32_t p1_end            = (band_y1 + r2 < height) ? (band_y1 + r2) : height;
        uint32_t save_y0           = (band_y1 > r_tot) ? (band_y1 - r_tot) : 0U;
        uint32_t y_raw_start       = have_top_halo ? band_y0 : y_in_start;

        uint32_t seed_y0 = seed0;
        if (y_in_start > 0U) {
            zf_xm6_build_xorshift_jump_matrix(b32 * y_in_start, idm->s3.g_seed_jump, idm->s3.g_gf2_a, idm->s3.g_gf2_b);
            seed_y0 = zf_xm6_gf2_mat_vec(idm->s3.g_seed_jump, seed0);
        }
        if (multi_col) {
            zf_xm6_build_xorshift_jump_matrix(b32, idm->s3.g_seed_jump, idm->s3.g_gf2_a, idm->s3.g_gf2_b);
        }

        uint32_t x0 = 0U;
        while (x0 < width) {
            uint32_t rem = width - x0;
            uint32_t strip_w;
            if (rem <= HDF_STILL_GRAIN_TILE_W) {
                strip_w = rem;
            } else if (rem < HDF_STILL_GRAIN_TILE_W + 32U) {
                strip_w = (rem - 32U) & ~31U;
            } else {
                strip_w = HDF_STILL_GRAIN_TILE_W;
            }
            uint32_t x1      = x0 + strip_w;
            uint32_t hx0     = (x0 > 0U) ? (x0 - r_tot) : 0U;
            uint32_t hx1     = (x1 < width) ? (x1 + r_tot) : width;
            uint32_t noisy_len = hx1 - hx0;
            uint32_t p1_x0   = (x0 > 0U) ? (x0 - r2) : 0U;
            uint32_t p1_x1   = (x1 < width) ? (x1 + r2) : width;
            uint32_t p1_len  = p1_x1 - p1_x0;
            uint32_t x1_hdf  = (x1 < width) ? ((hx1 + 31U) & ~31U) : width;
            if (x1_hdf > width) x1_hdf = width;
            uint32_t hdf_len = x1_hdf - x0;

            uint32_t th_ax0  = hx0 & ~15U;
            uint32_t th_ax1  = (hx1 + 15U) & ~15U;
            if (th_ax1 > Z8_XM6_HDF_MAX_WIDTH) th_ax1 = Z8_XM6_HDF_MAX_WIDTH;
            uint32_t th_len  = th_ax1 - th_ax0;

            uint32_t start_blk = hx0 >> 5;
            uint32_t bit_off   = hx0 & 31U;
            uint32_t s_row     = seed_y0;
            XM6_NO_VEC_UNROLL
            for (uint32_t bi = 0U; bi < start_blk; ++bi) s_row = still_xorshift32_step(s_row);

            int pad_l = (x0 == 0U) ? 1 : 0;
            int pad_r = (x1 == width) ? 1 : 0;
            const uint8_t *x_idx_p;
            if (gc.fast_idx) {
                x_idx_p = idm->s3.g_idx_lut + xm6_umod32(hx0, gc.period);
            } else {
                still_grain_fill_x_idx(idm->s3.g_idx_lut, hx0, noisy_len, gc.M, gc.P, gc.S);
                x_idx_p = idm->s3.g_idx_lut;
            }

            uint32_t ring_base = HDF_STILL_GRAIN_ROW_PAD - (x0 - hx0);
            uint32_t off1      = HDF_STILL_GRAIN_ROW_PAD - (x0 - p1_x0);
            uint32_t p2_base   = off1;
            uint32_t p1_out_y  = p1_start;

            StillFusedS2State s2;
            s2.idm         = idm;
            s2.dma         = dma;
            s2.gc          = &gc;
            s2.dy_base     = dy_base;
            s2.dy_st       = dy_st;
            s2.dy_orig     = dy_orig;
            s2.height      = height;
            s2.x0          = x0;
            s2.strip_w     = strip_w;
            s2.r2          = r2;
            s2.p2_out_y    = band_y0;
            s2.row_end     = band_y1;
            s2.p2_in_last  = (r1 > 0U) ? (p1_end - 1U) : (y_in_end - 1U);
            s2.out_buf_idx = 0U;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
            s2.out_pend    = 0U;
            s2.out_tok     = 0U;
            NikonDmaDesc d_r_hdf;
            nikon_dma_prep_1d(&d_r_hdf,     NIKON_DMA_CH_READ,  hdf_len, NIKON_DMA_DIR_E2I);
            nikon_dma_prep_1d(&s2.out_desc, NIKON_DMA_CH_WRITE, strip_w, NIKON_DMA_DIR_I2E);
            uint32_t rx_primed  = 0U;
            uint32_t rx_tok     = 0U;
            uint32_t c_out_idx  = 0U;
            uint32_t c_out_pend = 0U;
            uint32_t c_out_tok  = 0U;
#endif
            uint32_t c_mod_acc = 0U;
            uint32_t y_per = xm6_umod32(y_in_start, gc.period);

            for (uint32_t y = y_in_start; y < y_in_end; ++y) {
                const uint8_t *grain_in_ptr;
                if (have_top_halo && y < band_y0) {
                    uint64_t th_addr = (uint64_t)(uintptr_t)ctx->ext->grain_top_halo[in_hbank][y - y_in_start];
                    hdf_dma_1d_r(dma, idm->s3.fg.in_y[0], th_addr + th_ax0, th_len);
                    grain_in_ptr = idm->s3.fg.in_y[0] + (hx0 - th_ax0);
                    if (need_save_bot && y >= save_y0) {
                        uint64_t bh_dst = (uint64_t)(uintptr_t)ctx->ext->grain_top_halo[out_hbank][y - save_y0] + x0;
                        const uint8_t *bh_src = idm->s3.fg.in_y[0] + (x0 - th_ax0);
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                        nikon_dma_desc_w_sync(bh_dst, bh_src, &s2.out_desc);
#else
                        hdf_dma_1d_w(dma, bh_dst, bh_src, strip_w);
#endif
                    }
                } else {
                    uint32_t yslot = y & 1U;
                    uint32_t cslot = is_nv12 ? ((y >> 1) & 1U) : yslot;
                    uint32_t cy    = is_nv12 ? (y >> 1) : y;
                    uint8_t *y_in_ptr = idm->s3.fg.in_y[yslot] + HDF_STILL_GRAIN_ROW_PAD;
                    uint8_t *c_in_ptr = idm->s3.fg1.in_c[cslot] + HDF_STILL_GRAIN_ROW_PAD;
                    uint32_t need_c_now = ((!mono || copy_c_mono) && (!is_nv12 || y == y_raw_start || (y & 1U) == 0U)) ? 1U : 0U;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                    if (!rx_primed) {
                        uint64_t sy_a = sy_base + (uint64_t)(y - sy_orig) * sy_st + x0;
                        if (need_c_now) {
                            nikon_dma_desc_r_nosync(y_in_ptr, sy_a, &d_r_hdf);
                            nikon_dma_desc_r_sync(c_in_ptr, sc_base + (uint64_t)(cy - sc_orig) * sc_st + x0, &d_r_hdf);
                        } else {
                            nikon_dma_desc_r_sync(y_in_ptr, sy_a, &d_r_hdf);
                        }
                        rx_primed = 1U;
                    } else {
                        nikon_dma_wait(NIKON_DMA_CH_READ, rx_tok);
                    }
                    if (y + 1U < y_in_end) {
                        uint32_t yn = y + 1U;
                        uint32_t nyslot = yn & 1U;
                        uint32_t ncslot = is_nv12 ? ((yn >> 1) & 1U) : nyslot;
                        uint32_t ncy    = is_nv12 ? (yn >> 1) : yn;
                        uint8_t *ny_p   = idm->s3.fg.in_y[nyslot] + HDF_STILL_GRAIN_ROW_PAD;
                        uint8_t *nc_p   = idm->s3.fg1.in_c[ncslot] + HDF_STILL_GRAIN_ROW_PAD;
                        uint64_t nsy_a  = sy_base + (uint64_t)(yn - sy_orig) * sy_st + x0;
                        if ((!mono || copy_c_mono) && (!is_nv12 || (yn & 1U) == 0U)) {
                            nikon_dma_desc_r_nosync(ny_p, nsy_a, &d_r_hdf);
                            rx_tok = nikon_dma_desc_r_async(nc_p, sc_base + (uint64_t)(ncy - sc_orig) * sc_st + x0, &d_r_hdf);
                        } else {
                            rx_tok = nikon_dma_desc_r_async(ny_p, nsy_a, &d_r_hdf);
                        }
                    }
#else
                    hdf_dma_1d_r(dma, y_in_ptr, sy_base + (uint64_t)(y - sy_orig) * sy_st + x0, hdf_len);
                    if (need_c_now) {
                        hdf_dma_1d_r(dma, c_in_ptr, sc_base + (uint64_t)(cy - sc_orig) * sc_st + x0, hdf_len);
                    }
#endif
                    uint32_t is_halo = (y < band_y0 || y >= band_y1) ? 1U : 0U;
                    uint32_t cmode = HDF_CHROMA_422_DIRECT;
                    if (is_nv12) {
                        if (is_halo) {
                            cmode = HDF_CHROMA_420_EVEN;
                        } else if ((y & 1U) == 0U) {
                            cmode = (y + 1U < height) ? HDF_CHROMA_420_EVEN : HDF_CHROMA_422_DIRECT;
                        } else {
                            cmode = HDF_CHROMA_420_ODD;
                        }
                    }

                    uint32_t mod = still_s3_hdf_one_row_slice(ctx, y, y_in_ptr, c_in_ptr, NULL, NULL,
                                                              x0, hdf_len, cmode, use_vperm,
                                                              any_ch_nz, &cached_gy0, &cached_gy1);

                    if (!is_halo) {
                        if (is_nv12 && cmode == HDF_CHROMA_420_EVEN) {
                            c_mod_acc = mod;
                        } else if (is_nv12 && cmode == HDF_CHROMA_420_ODD) {
                            c_mod_acc |= mod;
                        } else {
                            c_mod_acc = mod;
                        }
                        uint32_t write_c = 0U;
                        if (!mono) {
                            if ((!is_nv12 || cmode != HDF_CHROMA_420_EVEN) && (!in_place || c_mod_acc)) {
                                write_c = 1U;
                            }
                        } else if (copy_c_mono && (!is_nv12 || (y & 1U) == 0U)) {
                            write_c = 1U;
                        }
                        if (write_c) {
                            uint64_t c_dst = dc_base + (uint64_t)(cy - dc_orig) * dc_st + x0;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                            uint8_t *co_p = idm->s3.fg1.out_c[c_out_idx];
                            xm6_vpu_memcpy(co_p, c_in_ptr, strip_w);
                            if (c_out_pend) {
                                nikon_dma_wait(NIKON_DMA_CH_WRITE, c_out_tok);
                            }
                            c_out_tok  = nikon_dma_desc_w_async(c_dst, co_p, &s2.out_desc);
                            c_out_pend = 1U;
                            c_out_idx  ^= 1U;
#else
                            hdf_dma_1d_w(dma, c_dst, c_in_ptr, strip_w);
#endif
                        }
                        if (gc.sharp) {
                            xm6_vpu_memcpy(idm->s3.fg.hy_ring[y & 7U], y_in_ptr, strip_w);
                        }
                        if (need_save_bot && y >= save_y0) {
                            uint64_t bh_dst = (uint64_t)(uintptr_t)ctx->ext->grain_top_halo[out_hbank][y - save_y0] + x0;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                            nikon_dma_desc_w_sync(bh_dst, y_in_ptr, &s2.out_desc);
#else
                            hdf_dma_1d_w(dma, bh_dst, y_in_ptr, strip_w);
#endif
                        }
                    }

                    uint32_t hy_idx = y - y_in_start;
                    if (x0 > 0U) {
                        XM6_NO_VEC_UNROLL
                        for (uint32_t k = 0U; k < r_tot; ++k) {
                            y_in_ptr[-(int32_t)r_tot + (int32_t)k] = idm->s3.fg.left_halo[hy_idx][k];
                        }
                        grain_in_ptr = y_in_ptr - r_tot;
                    } else {
                        grain_in_ptr = y_in_ptr;
                    }
                    if (x1 < width) {
                        XM6_NO_VEC_UNROLL
                        for (uint32_t k = 0U; k < r_tot; ++k) {
                            idm->s3.fg.left_halo[hy_idx][k] = y_in_ptr[strip_w - r_tot + k];
                        }
                    }
                }

                uint32_t y_idx = gc.fast_idx
                    ? idm->s3.g_idx_lut[y_per]
                    : xm6_umod32(xm6_udiv32(y, gc.P) * gc.S + xm6_umod32(y, gc.P), gc.M);
                if (++y_per == gc.period) y_per = 0U;
                const int16_t *gm_row = idm->s3.grain_map + (size_t)y_idx * gc.M;
                uint32_t ym5 = still_mod5(y);
                uint32_t s_after;

                if (!gc.sharp) {
                    uint8_t *dst_slot = (r1 > 0U)
                        ? (idm->s3.fg.ring1.u8[ym5] + ring_base)
                        : (idm->s3.fg1.ring2.u8[ym5] + ring_base);
                    s_after = zf_xm6_apply_line_exact(grain_in_ptr, dst_slot, gm_row, x_idx_p,
                                                      idm->s3.g_tone_lut, noisy_len, s_row, bit_off, gc.std_tone);
                    zf_xm6_pad_row_u8(dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
                } else if (gc.gm_s127) {
                    int8_t *dst_slot = (r1 > 0U)
                        ? (idm->s3.fg.ring1.s8[ym5] + ring_base)
                        : (idm->s3.fg1.ring2.s8[ym5] + ring_base);
                    s_after = zf_xm6_apply_line_sharp_s8(grain_in_ptr, dst_slot, gm_row, x_idx_p,
                                                         idm->s3.g_tone_lut, noisy_len, s_row, bit_off, gc.std_tone);
                    zf_xm6_pad_row_u8((uint8_t *)dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
                } else {
                    int16_t *dst_slot = (r1 > 0U)
                        ? (idm->s3.fg.ring1.s16[ym5] + ring_base)
                        : (idm->s3.fg1.ring2.s16[ym5] + ring_base);
                    s_after = zf_xm6_apply_line_sharp_s16(grain_in_ptr, dst_slot, gm_row, x_idx_p,
                                                          idm->s3.g_tone_lut, noisy_len, s_row, bit_off,
                                                          gc.std_tone, gc.gm_s511);
                    zf_xm6_pad_row_s16(dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
                }

                s_row = multi_col ? zf_xm6_gf2_mat_vec(idm->s3.g_seed_jump, s_row) : s_after;

                if (r1 > 0U) {
                    while (p1_out_y < p1_end && (y == y_in_end - 1U || p1_out_y + r1 <= y)) {
                        uint32_t oy1  = p1_out_y;
                        uint32_t j_m2 = still_mod5(still_reflect101((int32_t)oy1 - 2, height));
                        uint32_t j_m1 = still_mod5(still_reflect101((int32_t)oy1 - 1, height));
                        uint32_t j_0  = still_mod5(oy1);
                        uint32_t j_p1 = still_mod5(still_reflect101((int32_t)oy1 + 1, height));
                        uint32_t j_p2 = still_mod5(still_reflect101((int32_t)oy1 + 2, height));
                        if (!gc.sharp) {
                            uint8_t *p2_slot = idm->s3.fg1.ring2.u8[j_0] + p2_base;
                            zf_xm6_blur5_u8_row(idm->s3.fg.ring1.u8[j_m2] + off1,
                                                idm->s3.fg.ring1.u8[j_m1] + off1,
                                                idm->s3.fg.ring1.u8[j_0]  + off1,
                                                idm->s3.fg.ring1.u8[j_p1] + off1,
                                                idm->s3.fg.ring1.u8[j_p2] + off1, p2_slot, p1_len);
                            zf_xm6_pad_row_u8(p2_slot, p1_len, r2, pad_l, pad_r);
                        } else if (gc.gm_s127) {
                            int8_t *p2_slot = idm->s3.fg1.ring2.s8[j_0] + p2_base;
                            zf_xm6_blur5_s8_row(idm->s3.fg.ring1.s8[j_m2] + off1,
                                                idm->s3.fg.ring1.s8[j_m1] + off1,
                                                idm->s3.fg.ring1.s8[j_0]  + off1,
                                                idm->s3.fg.ring1.s8[j_p1] + off1,
                                                idm->s3.fg.ring1.s8[j_p2] + off1, p2_slot, p1_len);
                            zf_xm6_pad_row_u8((uint8_t *)p2_slot, p1_len, r2, pad_l, pad_r);
                        } else {
                            int16_t *p2_slot = idm->s3.fg1.ring2.s16[j_0] + p2_base;
                            zf_xm6_blur5_s16_row(idm->s3.fg.ring1.s16[j_m2] + off1,
                                                 idm->s3.fg.ring1.s16[j_m1] + off1,
                                                 idm->s3.fg.ring1.s16[j_0]  + off1,
                                                 idm->s3.fg.ring1.s16[j_p1] + off1,
                                                 idm->s3.fg.ring1.s16[j_p2] + off1,
                                                 p2_slot, p1_len, gc.gm_s16k);
                            zf_xm6_pad_row_s16(p2_slot, p1_len, r2, pad_l, pad_r);
                        }
                        still_s3_fused_pump_stage2(&s2, oy1);
                        p1_out_y++;
                    }
                } else {
                    still_s3_fused_pump_stage2(&s2, y);
                }
            }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
            if (s2.out_pend)  nikon_dma_wait(NIKON_DMA_CH_WRITE, s2.out_tok);
            if (c_out_pend)   nikon_dma_wait(NIKON_DMA_CH_WRITE, c_out_tok);
#endif
            x0 = x1;
        }

        cur_halo_y_end = band_y1;
        cur_halo_bank  = out_hbank;
        band_y0        = band_y1;
    }

    if (y_end < height) {
        still_store_persist_hdr(ctx, cur_halo_y_end, cur_halo_bank);
    }
}

static XM6_MINSIZE int32_t run_still_general(const Z8Xm6HdfParams *in,
                                             const Z8Xm6HdfOutParam *out,
                                             Xm6StillV2IdmWs *idm,
                                             Xm6StillV2ExtWs *ext,
                                             const HdfDmaCtx *dma,
                                             Z8Xm6HdfProfile *prof)
{
    StillRunCtx ctx;
    Z8Xm6StillSubParam sub;
    uint32_t width  = (uint32_t)in->src.width;
    uint32_t height = (uint32_t)in->src.height;
    uint32_t level  = in->level;
    const HdfPreset *pr = &k_hdf_presets[level];
    const HdfStylePreset *sp = &k_hdf_style_presets[in->style];

    uint32_t b = 1U, gw, gh, gws;
    XM6_NO_VEC_UNROLL
    for (;;) {
        gw  = xm6_udiv32(width  + b - 1U, b);
        gh  = xm6_udiv32(height + b - 1U, b);
        gws = (gw + 7U) & ~7U;
        if (gw <= HDF_GRID_MAX_DIM && gh <= HDF_GRID_MAX_DIM &&
            (uint64_t)gws * gh <= HDF_GRID_N0_CAP) {
            break;
        }
        ++b;
    }
    uint32_t gw1 = (gw  + 1U) / 2U, gh1 = (gh  + 1U) / 2U, gws1 = (gw1 + 7U) & ~7U;
    uint32_t gw2 = (gw1 + 1U) / 2U, gh2 = (gh1 + 1U) / 2U, gws2 = (gw2 + 7U) & ~7U;

    uint32_t max_g = (gw > gh) ? gw : gh;
    uint32_t r1    = 1U;
    uint32_t r2    = xm6_udiv32(max_g * (uint32_t)sp->still_r2_num + 150U, 300U);
    if (r2 < 1U) r2 = 1U;
    if (r2 > 6U) r2 = 6U;
    uint32_t r3    = xm6_udiv32(max_g * (uint32_t)sp->still_r3_num + 150U, 300U);
    if (r3 < 2U) r3 = 2U;
    if (r3 > 6U) r3 = 6U;

    uint32_t s1_step  = (b >= 12U) ? 4U : ((b >= 6U) ? 2U : 1U);
    uint32_t s1_sh    = (s1_step == 4U) ? 2U : ((s1_step == 2U) ? 1U : 0U);
    uint32_t is_10bit = (in->src.format == Z8_XM6_FMT_HIF10_420) ? 1U : 0U;
    uint32_t is_nv12  = (in->src.format == Z8_XM6_FMT_NV12 || is_10bit) ? 1U : 0U;

    uint8_t  stage_mask        = Z8_XM6_HDF_STILL_STAGE_ALL;
    uint8_t  buf_shifted       = 0U;
    uint8_t  explicit_in_place = 0U;
    uint8_t  fused_grain       = 0U;
    uint16_t s1_gy_start       = 0U;
    uint16_t s1_gy_end         = (uint16_t)gh;
    uint16_t s3_row_start      = 0U;
    uint16_t s3_row_end        = (uint16_t)height;
    uint16_t src_row_origin    = 0U;
    uint16_t dst_row_origin    = 0U;
    int      has_sub           = 0;

    if ((in->fused_flags & Z8_XM6_HDF_FLAG_STILL_SUBPARAM) != 0U) {
        uint64_t sp_addr = ((uint64_t)in->gtile_addr_hi << 32) | (uint64_t)in->gtile_addr_lo;
        if (sp_addr == 0ULL) {
            return Z8_XM6_DSP_ERR_INVALID_PARAM;
        }
        hdf_dma_1d_r(dma, (void *)idm, sp_addr, sizeof(sub));
        memcpy(&sub, (const void *)idm, sizeof(sub));
        if (sub.magic != Z8_XM6_HDF_STILL_SUBPARAM_MAGIC ||
            sub.stage_mask == 0U || (sub.stage_mask & ~0x07U) != 0U ||
            (sub.grain_flags & ~0x07U) != 0U) {
            return Z8_XM6_DSP_ERR_INVALID_PARAM;
        }
        stage_mask        = sub.stage_mask;
        buf_shifted       = (sub.grain_flags & Z8_XM6_HDF_STILL_BUF_SHIFTED) ? 1U : 0U;
        explicit_in_place = (sub.grain_flags & Z8_XM6_HDF_STILL_IN_PLACE) ? 1U : 0U;
        fused_grain       = (sub.grain_flags & Z8_XM6_HDF_STILL_GRAIN_ENABLE) ? 1U : 0U;
        if (fused_grain) {
            if (sub.blur_kernel_size >= 10U || (((0x2A9U >> sub.blur_kernel_size) & 1U) == 0U) ||
                (is_10bit && sub.blur_kernel_size != 0U) ||
                sub.map_dim == 0U || sub.map_dim > HDF_STILL_GRAIN_M_MAX ||
                sub.tile_period == 0U || sub.map_blend_weight > 16U ||
                sub.mapA_addr == 0ULL || sub.z8_mode_flags > 1U) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
        }
        if ((stage_mask & Z8_XM6_HDF_STILL_STAGE_1) != 0U) {
            if (sub.s1_gy_start >= gh) return Z8_XM6_DSP_ERR_INVALID_PARAM;
            uint32_t gcnt = sub.s1_gy_count ? (uint32_t)sub.s1_gy_count : (gh - sub.s1_gy_start);
            if (gcnt == 0U || (uint32_t)sub.s1_gy_start + gcnt > gh) return Z8_XM6_DSP_ERR_INVALID_PARAM;
            s1_gy_start = sub.s1_gy_start;
            s1_gy_end   = (uint16_t)((uint32_t)sub.s1_gy_start + gcnt);
        }
        if ((stage_mask & Z8_XM6_HDF_STILL_STAGE_3) != 0U) {
            if (sub.row_start >= height) return Z8_XM6_DSP_ERR_INVALID_PARAM;
            uint32_t rcnt = sub.row_count ? (uint32_t)sub.row_count : (height - sub.row_start);
            if (rcnt == 0U || (uint32_t)sub.row_start + rcnt > height) return Z8_XM6_DSP_ERR_INVALID_PARAM;
            if (is_nv12 && (((sub.row_start & 1U) != 0U) ||
                            (((rcnt & 1U) != 0U) && ((uint32_t)sub.row_start + rcnt < height)))) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            s3_row_start = sub.row_start;
            s3_row_end   = (uint16_t)((uint32_t)sub.row_start + rcnt);
        }
        if (buf_shifted) {
            if (sub.src_row_origin > height || sub.dst_row_origin > height) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            if (is_nv12 && (((sub.src_row_origin & 1U) != 0U) || ((sub.dst_row_origin & 1U) != 0U))) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            src_row_origin = sub.src_row_origin;
            dst_row_origin = sub.dst_row_origin;
        }
        has_sub = 1;
    }

    ctx.in                = in;
    ctx.out               = out;
    ctx.idm               = idm;
    ctx.ext               = ext;
    ctx.dma               = dma;
    ctx.prof              = prof;
    ctx.pr                = pr;
    ctx.sp                = sp;
    ctx.sub               = has_sub ? &sub : NULL;
    ctx.pyr.gw            = gw;   ctx.pyr.gh   = gh;   ctx.pyr.gws  = gws;
    ctx.pyr.gw1           = gw1;  ctx.pyr.gh1  = gh1;  ctx.pyr.gws1 = gws1;
    ctx.pyr.gw2           = gw2;  ctx.pyr.gh2  = gh2;  ctx.pyr.gws2 = gws2;
    ctx.pyr.r1            = r1;   ctx.pyr.r2   = r2;   ctx.pyr.r3   = r3;
    uint32_t wl_s         = (level >= 1U && level <= 3U) ? (level - 1U) : 0U;
    ctx.pyr.w1            = sp->w[wl_s][0]; ctx.pyr.w2 = sp->w[wl_s][1]; ctx.pyr.w3 = sp->w[wl_s][2];
    ctx.pyr.k_q12         = pr->k_q12;
    ctx.width             = (uint16_t)width;
    ctx.height            = (uint16_t)height;
    ctx.is_nv12           = (uint8_t)is_nv12;
    ctx.is_10bit          = (uint8_t)is_10bit;
    ctx.mono              = in->monochrome ? 1U : 0U;
    ctx.lvl_idx           = (level >= 1U && level <= 3U) ? (uint8_t)(level - 1U) : 0U;
    ctx.b                 = (uint16_t)b;
    ctx.s1_step           = (uint8_t)s1_step;
    ctx.s1_sh             = (uint8_t)s1_sh;
    ctx.s1_mask           = (uint8_t)(s1_step - 1U);
    ctx.s1_sub_w          = (uint16_t)(width >> s1_sh);
    ctx.s1_gy_start       = s1_gy_start;
    ctx.s1_gy_end         = s1_gy_end;
    ctx.s3_row_start      = s3_row_start;
    ctx.s3_row_end        = s3_row_end;
    ctx.src_row_origin    = src_row_origin;
    ctx.dst_row_origin    = dst_row_origin;
    ctx.stage_mask        = stage_mask;
    ctx.buf_shifted       = buf_shifted;
    ctx.explicit_in_place = explicit_in_place;
    ctx.fused_grain       = fused_grain;
    ctx.ch_nz[0]          = 0U;
    ctx.ch_nz[1]          = 0U;
    ctx.ch_nz[2]          = 0U;
    ctx.grain_halo_y_end  = 0xFFFFFFFFU;
    ctx.grain_halo_bank   = 0U;

    if (prof) {
        prof->engine_used = Z8_XM6_HDF_MODE_STILL_GENERAL;
        prof->grid_b      = b;
        prof->s1_step     = s1_step;
        prof->gw          = gw;
        prof->gh          = gh;
        prof->r1          = r1;
        prof->r2          = r2;
        prof->r3          = r3;
    }

    int need_load_hdr = (((stage_mask & Z8_XM6_HDF_STILL_STAGE_1) == 0U) ||
                         (s1_gy_start > 0U)) ? 1 : 0;
    if (need_load_hdr) {
        int32_t hrc = still_load_persist_hdr(&ctx);
        if (hrc != Z8_XM6_DSP_OK) {
            return hrc;
        }
    }

    uint64_t c_s1_start = xm6_read_cycles();
    if ((stage_mask & Z8_XM6_HDF_STILL_STAGE_1) != 0U) {
        run_still_stage1(&ctx);
        if (has_sub && (stage_mask & Z8_XM6_HDF_STILL_STAGE_3) == 0U) {
            still_store_persist_hdr(&ctx, 0xFFFFFFFFU, 0U);
        }
    }
    uint64_t c_s2_start = xm6_read_cycles();
    if ((stage_mask & Z8_XM6_HDF_STILL_STAGE_2) != 0U) {
        run_still_stage2(&ctx);
        if (has_sub && (stage_mask & Z8_XM6_HDF_STILL_STAGE_3) == 0U) {
            still_store_persist_hdr(&ctx, 0xFFFFFFFFU, 0U);
        }
    }
    uint64_t c_s3_start = xm6_read_cycles();
    if ((stage_mask & Z8_XM6_HDF_STILL_STAGE_3) != 0U) {
        if (fused_grain) {
            run_still_stage3_fused_grain(&ctx);
        } else {
            run_still_stage3(&ctx);
        }
    }
    uint64_t c_end = xm6_read_cycles();

    if (prof) {
        prof->stage1_cycles = (c_s2_start >= c_s1_start) ? (c_s2_start - c_s1_start) : 0ULL;
        prof->stage2_cycles = (c_s3_start >= c_s2_start) ? (c_s3_start - c_s2_start) : 0ULL;
        prof->stage3_cycles = (c_end >= c_s3_start)      ? (c_end - c_s3_start)      : 0ULL;
        prof->total_cycles  = (c_end >= c_s1_start)      ? (c_end - c_s1_start)      : 0ULL;
    }

    return Z8_XM6_DSP_OK;
}

extern "C" {

XM6_MINSIZE void z8_xm6_hdf_init_params(Z8Xm6HdfParams *in,
                            uint8_t level,
                            uint8_t monochrome,
                            uint8_t mode)
{
    memset(in, 0, sizeof(*in));
    in->bypass_flag   = (level == Z8_XM6_HDF_LEVEL_OFF) ? 1 : 0;
    in->level         = level;
    in->monochrome    = monochrome;
    in->mode          = mode;
    in->knee_q16      = 0U;
    in->neutrality_q8 = 0xFFFFU;
    in->ev_gain_q8    = 256U;
    in->white[0]      = 255U;
    in->white[1]      = 255U;
    in->white[2]      = 255U;
}

XM6_MINSIZE uint16_t z8_xm6_hdf_ev_gain_from_ev256(int32_t scene_ev256)
{
    int32_t dev = 2560 - scene_ev256;
    if (dev < -1536) dev = -1536;
    if (dev >  1536) dev =  1536;
    return (uint16_t)(256 + ashr_s32(dev * 32, 10U));
}

XM6_MINSIZE int32_t ricoh_hdf_xm6_v2_run(const Z8Xm6HdfParams *in,
                             const Z8Xm6HdfOutParam *out,
                             void *idm_workspace,
                             size_t idm_workspace_bytes,
                             void *ext_workspace,
                             size_t ext_workspace_bytes,
                             const Z8Xm6DmaOps *dma_ops,
                             Z8Xm6HdfProfile *profile)
{
    if (profile) {
        memset(profile, 0, sizeof(*profile));
    }
    if (!in || !out || !idm_workspace || !ext_workspace ||
        idm_workspace_bytes < Z8_XM6_HDF_IDM_BYTES ||
        ext_workspace_bytes < sizeof(Xm6LiveV2ExtWs)) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    if (in->bypass_flag == 1 || in->level == Z8_XM6_HDF_LEVEL_OFF) {
        return Z8_XM6_DSP_OK;
    }
    if (in->level > Z8_XM6_HDF_LEVEL_STRONG || in->style >= Z8_XM6_HDF_STYLE_COUNT ||
        in->monochrome > 1U ||
        in->mode > Z8_XM6_HDF_MODE_LIVE_EVF_256_YC ||
        (in->fused_flags & ~0x0FU) != 0U) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    if (in->src.width <= 0 || in->src.height <= 0 ||
        (uint32_t)in->src.width > Z8_XM6_HDF_MAX_WIDTH ||
        (uint32_t)in->src.height > Z8_XM6_HDF_MAX_HEIGHT ||
        ((uint32_t)in->src.width & 3U) != 0U) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    if (in->src.format != Z8_XM6_FMT_NV16 &&
        in->src.format != Z8_XM6_FMT_NV12 &&
        in->src.format != Z8_XM6_FMT_HIF10_420 &&
        !(in->monochrome && in->src.format == Z8_XM6_FMT_Y_ONLY)) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    uint32_t min_stride = (in->src.format == Z8_XM6_FMT_HIF10_420)
        ? (xm6_udiv32((uint32_t)in->src.width + 2U, 3U) * 4U)
        : (uint32_t)in->src.width;
    if (in->src.plane_addr[0] == 0U || out->plane_addr[0] == 0U ||
        (uint32_t)in->src.stride[0] < min_stride ||
        (uint32_t)out->stride[0] < min_stride) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    if (!in->monochrome) {
        if (in->src.plane_addr[1] == 0U || out->plane_addr[1] == 0U ||
            (uint32_t)in->src.stride[1] < min_stride ||
            (uint32_t)out->stride[1] < min_stride) {
            return Z8_XM6_DSP_ERR_INVALID_PARAM;
        }
    }
    {
        uint64_t gtile_addr = ((uint64_t)in->gtile_addr_hi << 32) | (uint64_t)in->gtile_addr_lo;
        if ((in->fused_flags & Z8_XM6_HDF_FLAG_FUSED_GTILE) != 0U && gtile_addr == 0ULL) {
            return Z8_XM6_DSP_ERR_INVALID_PARAM;
        }
        if ((in->fused_flags & Z8_XM6_HDF_FLAG_TEE_LBUF) != 0U) {
            if (in->src.plane_addr[2] == 0ULL) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            if (!in->monochrome && out->plane_addr[2] == 0ULL) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            if (in->src.stride[2] != 0 && in->src.stride[2] < in->src.width) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            if (!in->monochrome && out->stride[2] != 0 && out->stride[2] < in->src.width) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
        }
    }

    HdfDmaCtx dma;
    dma.ops  = dma_ops;
    dma.prof = profile;

#if defined(__cevaxm6__)
    int is_live_dim = (in->src.width == (int32_t)HDF_LIVE_W &&
                       (in->src.height == 680 || in->src.height == 682) &&
                       in->src.format == Z8_XM6_FMT_NV12);
    int is_evf_dim  = (in->src.width == (int32_t)HDF_EVF_W &&
                       in->src.height >= 850 && in->src.height <= 856 &&
                       ((uint32_t)in->src.height & 1U) == 0U &&
                       in->src.format == Z8_XM6_FMT_NV12);

    if (in->mode == Z8_XM6_HDF_MODE_LIVE_256_YC) {
        if (!is_live_dim || (in->fused_flags & Z8_XM6_HDF_FLAG_STILL_SUBPARAM) != 0U) {
            return Z8_XM6_DSP_ERR_INVALID_PARAM;
        }
        return run_live_256_yc(in, out, (Xm6LiveV2IdmWs *)idm_workspace,
                               (Xm6LiveV2ExtWs *)ext_workspace, &dma, profile);
    }
    if (in->mode == Z8_XM6_HDF_MODE_LIVE_EVF_256_YC) {
        if (!is_evf_dim || (in->fused_flags & Z8_XM6_HDF_FLAG_STILL_SUBPARAM) != 0U) {
            return Z8_XM6_DSP_ERR_INVALID_PARAM;
        }
        return run_live_evf_256_yc(in, out, (Xm6LiveV2IdmWs *)idm_workspace,
                                   (Xm6LiveV2ExtWs *)ext_workspace, &dma, profile);
    }
    if (in->mode == Z8_XM6_HDF_MODE_AUTO) {
        if (is_live_dim) {
            if ((in->fused_flags & Z8_XM6_HDF_FLAG_STILL_SUBPARAM) != 0U) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            return run_live_256_yc(in, out, (Xm6LiveV2IdmWs *)idm_workspace,
                                   (Xm6LiveV2ExtWs *)ext_workspace, &dma, profile);
        }
        if (is_evf_dim) {
            if ((in->fused_flags & Z8_XM6_HDF_FLAG_STILL_SUBPARAM) != 0U) {
                return Z8_XM6_DSP_ERR_INVALID_PARAM;
            }
            return run_live_evf_256_yc(in, out, (Xm6LiveV2IdmWs *)idm_workspace,
                                       (Xm6LiveV2ExtWs *)ext_workspace, &dma, profile);
        }
    }
#endif
    if (in->fused_flags != 0U && in->fused_flags != Z8_XM6_HDF_FLAG_STILL_SUBPARAM) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    if (ext_workspace_bytes < sizeof(Xm6StillV2ExtWs)) {
        return Z8_XM6_DSP_ERR_INVALID_PARAM;
    }
    return run_still_general(in, out, (Xm6StillV2IdmWs *)idm_workspace,
                             (Xm6StillV2ExtWs *)ext_workspace, &dma, profile);
}

#ifdef XM6_TARGET_Z8_ELF0
XM6_MINSIZE int32_t Z8_RicohHdf_Slot41(const Z8Xm6HdfParams *in,
                           Z8Xm6HdfOutParam *out)
{
    void *idm_buf = (void *)(uintptr_t)Z8_XM6_HDF_IDM_ADDR;
    void *ext_buf;
    size_t ext_len;
    if (in && in->ext_work_addr != 0ULL && in->ext_work_bytes >= Z8_XM6_HDF_EXT_BYTES) {
        ext_buf = (void *)(uintptr_t)(uint32_t)in->ext_work_addr;
        ext_len = (size_t)in->ext_work_bytes;
    } else {
        ext_buf = (void *)(uintptr_t)(Z8_XM6_HDF_EXT_ADDR + 64U);
        ext_len = (size_t)(Z8_XM6_HDF_EXT_BYTES - 64U);
    }
    return ricoh_hdf_xm6_v2_run(in, out, idm_buf, Z8_XM6_HDF_IDM_BYTES,
                                ext_buf, ext_len, NULL, NULL);
}
#endif

} /* extern "C" */
