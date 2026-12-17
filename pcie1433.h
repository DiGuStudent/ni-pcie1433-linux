/* SPDX-License-Identifier: MIT
 *
 * Linux VFIO Userspace Driver & SDK for NI PCIe-1433 Camera Link Frame Grabber
 *
 * Supports:
 *   - Camera Link Base, Medium, Full, and 80-bit (Deca: 10-tap 8-bit & 8-tap 10-bit)
 *   - Area-Scan & Continuous Zero-Gap Line-Scan acquisition
 *   - Hardware ROI cropping & built-in FPGA test image generator
 *   - Multi-block chained / circular Scatter-Gather DMA over VFIO Type1 IOMMU + MSI
 *   - Camera Link Serial 16550A UART (9600 .. 921600 bps)
 *   - Power over Camera Link (PoCL), pixel clock detection & FPGA SYSMON temperature
 */

#ifndef PCIE1433_H
#define PCIE1433_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NI PCIe-1433 PCI Identification */
#define NI_PCI_VENDOR_ID        0x1093
#define NI_PCI_DEVICE_CHINCH    0xC4C4
#define NI_PCI_SUBDEV_PCIE1433  0x74B6

/* PCIe Bridge (CHInCh) Core Registers (BAR0 + 0x0000) */
#define CHINCH_REG_SIGNATURE    0x0000  /* Expected: 0xC0107AD0 */
#define CHINCH_SIGNATURE_VALUE  0xC0107AD0u
#define CHINCH_REG_REVISION     0x0008
#define CHINCH_REG_CAPABILITIES 0x000C
#define CHINCH_REG_DMA_BASE     0x001C
#define CHINCH_REG_IRQ_MASK     0x005C
#define CHINCH_REG_IRQ_EVENT    0x0068
#define CHINCH_REG_PCIE_CFG     0x00A4

/* FPGA Bitstream Loader Window (BAR0 + 0x0440 for rev >= 2, else 0x6000) */
#define LOADER_REG_CTRL         0x0000
#define LOADER_REG_MODE         0x0004
#define LOADER_REG_STATUS       0x0008  /* bit2=READY, bit3=ERR, bit5=DONE */
#define LOADER_REG_OFFSET       0x0010
#define LOADER_REG_LENGTH       0x0018
#define LOADER_REG_DATA         0x0020  /* 8-bit write port */

/* IOBus / FPGA Link Control (BAR0 + 0x0600) */
#define CHINCH_REG_FPGA_ISOLATE 0x0600
#define CHINCH_REG_IOBUS_CTRL   0x0604
#define CHINCH_REG_IOBUS_CFG    0x0680
#define CHINCH_REG_IOBUS_CMD    0x0688
#define CHINCH_REG_IOBUS_DATA   0x068C

/* Scatter-Gather DMA Channel Register Offsets (relative to dma_base + ch * dma_stride) */
#define CHINCH_DMA_CTRL0        0x0000
#define CHINCH_DMA_CTRL1        0x0008
#define CHINCH_DMA_STATUS       0x0038
#define CHINCH_DMA_SGL_ADDR_LO  0x0048
#define CHINCH_DMA_SGL_ADDR_HI  0x004C
#define CHINCH_DMA_SGL_SIZE     0x0050
#define CHINCH_DMA_MODE         0x0054  /* init:1; cfg:(val&~3)|2; bit26=ch_irq_en */
#define CHINCH_DMA_CMD          0x0058  /* 2=stop/reset, 5=start, 0x01000000=SGL IRQ */

/* FPGA Register Window (BAR0 + 0x4000, Virtex-5 XC5VLX50) */
#define FPGA_BASE               0x4000
#define FPGA_REG_BITSTREAM_SIG  (FPGA_BASE + 0x0010) /* Expected: 0x00001ABC */
#define FPGA_REG_SCRATCH        (FPGA_BASE + 0x0020)
#define FPGA_REG_SCRATCH_INV    (FPGA_BASE + 0x0028)
#define FPGA_REG_ERR_STATUS     (FPGA_BASE + 0x0030)
#define FPGA_REG_ACQ_MODE       (FPGA_BASE + 0x0050)
#define FPGA_REG_ACQ_COUNT      (FPGA_BASE + 0x0058)
#define FPGA_REG_FEATURES       (FPGA_BASE + 0x0060) /* bit28=PoCL capable */
#define FPGA_REG_CL_CONFIG      (FPGA_BASE + 0x0070)
#define FPGA_REG_TAP_X          (FPGA_BASE + 0x0078)
#define FPGA_REG_TAP_Y          (FPGA_BASE + 0x0080)
#define FPGA_REG_ROI_Y_START    (FPGA_BASE + 0x00A0) /* ROI Y start (lines) */
#define FPGA_REG_ROI_Y_LEN      (FPGA_BASE + 0x00A8) /* ROI Y height (lines; 0=continuous linescan) */
#define FPGA_REG_ROI_X_START    (FPGA_BASE + 0x00B0) /* ROI X start (8-byte qwords) */
#define FPGA_REG_ROI_X_LEN      (FPGA_BASE + 0x00B8) /* ROI X length (8-byte qwords) */
#define FPGA_REG_ROI_X_PAD      (FPGA_BASE + 0x00C0) /* Sub-qword pre/post byte padding */
#define FPGA_REG_TAP_MASK       (FPGA_BASE + 0x00C8)
#define FPGA_REG_TEST_Y         (FPGA_BASE + 0x00D0)
#define FPGA_REG_TEST_X         (FPGA_BASE + 0x00D8)
#define FPGA_REG_POCL_CTRL      (FPGA_BASE + 0x00E0)
#define FPGA_REG_POCL_STATUS    (FPGA_BASE + 0x00E8)
#define FPGA_REG_TEST_CTRL      (FPGA_BASE + 0x00F0)
#define FPGA_REG_POCL_EXTRA     (FPGA_BASE + 0x00F8)
#define FPGA_REG_BUSY           (FPGA_BASE + 0x0140) /* bit0=busy */
#define FPGA_REG_CLK_CTRL       (FPGA_BASE + 0x0200) /* 1=detect clk, 0x100=arm, 0=stop */
#define FPGA_REG_CLK_STATUS     (FPGA_BASE + 0x0208) /* bit1=done, bit0=locked */
#define FPGA_REG_CMD            (FPGA_BASE + 0x0210) /* 0x80000000=rst, 0x40000000=ch_rst, 1=GO */
#define FPGA_REG_PACK_EXTRA     (FPGA_BASE + 0x0240)
#define FPGA_REG_IRQ_CTRL       (FPGA_BASE + 0x0250) /* 0x100=en, 0x200=dis */
#define FPGA_REG_IRQ_STATUS     (FPGA_BASE + 0x0258)
#define FPGA_REG_TRIG_ENABLE    (FPGA_BASE + 0x0300)
#define FPGA_REG_TRIG_ROUTE     (FPGA_BASE + 0x0308)
#define FPGA_REG_TRIG_COUNT     (FPGA_BASE + 0x0310)
#define FPGA_REG_LIVE_INFO0     (FPGA_BASE + 0x0338)
#define FPGA_REG_LIVE_INFO1     (FPGA_BASE + 0x0340)
#define FPGA_REG_LIVE_INFO2     (FPGA_BASE + 0x0348)
#define FPGA_REG_ENC_A          (FPGA_BASE + 0x0360)
#define FPGA_REG_ENC_B          (FPGA_BASE + 0x0368)
#define FPGA_REG_ENC_CTRL       (FPGA_BASE + 0x0370)
#define FPGA_REG_PIXEL_PACK     (FPGA_BASE + 0x03E8)
#define FPGA_REG_SYSMON_TEMP    (FPGA_BASE + 0x06D8) /* Virtex-5 SYSMON 10-bit ADC */

/* Camera Link Serial 16550A UART (BAR0 + 0x4700, 8-byte stride) */
#define UART_BASE               (FPGA_BASE + 0x0700)
#define UART_STRIDE             8
#define UART_RBR_THR_DLL        (UART_BASE + 0 * UART_STRIDE)
#define UART_IER_DLM            (UART_BASE + 1 * UART_STRIDE)
#define UART_IIR_FCR            (UART_BASE + 2 * UART_STRIDE)
#define UART_LCR                (UART_BASE + 3 * UART_STRIDE)
#define UART_MCR                (UART_BASE + 4 * UART_STRIDE)
#define UART_LSR                (UART_BASE + 5 * UART_STRIDE)
#define UART_MSR                (UART_BASE + 6 * UART_STRIDE)

/* Scatter-Gather DMA Binary Descriptor Structures */
struct __attribute__((packed)) chinch_sgl_header {
    uint32_t next_block_size;
    uint32_t flags;                 /* bit 31 = 1: terminal block; 0: chain to next */
    uint64_t next_block_phys_addr;
};

struct __attribute__((packed)) chinch_sgl_data_desc {
    uint32_t transfer_bytes;
    uint32_t flags;                 /* bit 31 = 0: data transfer */
    uint64_t dst_phys_addr;
};

struct __attribute__((packed)) chinch_sgl_regwrite_desc {
    uint32_t write_value;
    uint32_t cmd_and_offset;        /* 0x90000000 | (bar0_offset & 0x07FFFFFF) */
};

typedef enum {
    CL_MODE_BASE  = 0,              /* Base: 1..3 taps, X chip only */
    CL_MODE_MED   = 1,              /* Medium: X+Y chips (e.g. 4 taps) */
    CL_MODE_FULL  = 2,              /* Full: X+Y+Z chips (e.g. 8-tap 8-bit) */
    CL_MODE_80BIT = 3,              /* 80-bit Deca: X+Y+Z (10-tap 8-bit or 8-tap 10-bit) */
} pcie1433_cl_mode_t;

typedef enum {
    CL_BITMAP_STANDARD    = 0,      /* Standard Camera Link / 80-bit Standard */
    CL_BITMAP_TENTAP_ALT1 = 1,      /* 10-tap Alt1 */
    CL_BITMAP_POCL_LITE   = 2,      /* PoCL-Lite */
} pcie1433_bit_mapping_t;

typedef enum {
    CL_TEST_NONE           = 0,     /* Real Camera Link camera input */
    CL_TEST_HDOWN          = 1,
    CL_TEST_HXOR_DOWN      = 2,
    CL_TEST_VDOWN          = 3,
    CL_TEST_VXOR_DOWN      = 4,
    CL_TEST_INDEXED_HBAR   = 5,
    CL_TEST_2D_RAMP        = 6,     /* Built-in 2D Ramp test pattern */
} pcie1433_test_image_t;

typedef struct {
    pcie1433_cl_mode_t cl_mode;
    pcie1433_bit_mapping_t bit_mapping;
    uint32_t width;                 /* Full sensor/camera width (pixels) */
    uint32_t height;                /* Full sensor/camera height (lines) */
    uint32_t roi_left;              /* Hardware ROI left (0 = full width) */
    uint32_t roi_top;               /* Hardware ROI top (0 = full height) */
    uint32_t roi_width;             /* Hardware ROI width (0 = use width) */
    uint32_t roi_height;            /* Hardware ROI height (0 = use height) */
    uint32_t bit_depth;             /* 8, 10, 12, 14, 16, 24, 32 */
    uint32_t bits_per_comp;         /* 8, 10, 12, 14, 16 */
    uint32_t num_components;        /* 1=Mono, 3=RGB */
    uint32_t num_phantom;           /* 0=Mono, 1=RGB32 */
    uint32_t num_taps;              /* Base: 1/2/3; Med: 4; Full: 4/8; 80-bit: 8 or 10 */
    uint32_t x_zones;               /* usually 1 (2 for 8-tap 10-bit) */
    uint32_t taps_per_x_zone;       /* usually == num_taps (4 for 8-tap 10-bit) */
    uint32_t y_zones;               /* usually 1 */
    uint32_t taps_per_y_zone;       /* usually 1 */
    uint32_t x_extractor;           /* 0=Left, 1=LineEnds, 4=Right */
    uint32_t y_extractor;           /* 0=Top, 1=ColumnEnds */
    uint32_t time_slots;            /* usually 1 */
    uint32_t dval_mode;             /* 0=ignore DVAL, 1=use DVAL */
    bool fval_high_true;
    bool lval_high_true;
    bool dval_high_true;
    bool linescan;
    bool continuous;
    bool fast_rearm;
    pcie1433_test_image_t test_image;
    uint32_t test_frame_blanking;   /* lines of frame blanking (test mode) */
    uint32_t test_line_blanking;    /* clocks of line blanking (test mode) */
} pcie1433_acq_cfg_t;

typedef struct {
    void *vaddr;
    uint64_t iova;
    size_t size;
} pcie1433_dma_buf_t;

typedef struct {
    char bdf[32];
    int iommu_group;
    int container_fd;
    int group_fd;
    int device_fd;
    int irq_event_fd;
    int irq_type;                   /* -1=poll, 0=INTx, 1=MSI */
    volatile uint8_t *bar0;
    size_t bar0_size;
    uint64_t bar0_offset;
    uint64_t cfg_offset;
    /* Bridge capabilities discovered from BAR0 */
    uint32_t chinch_rev;
    uint32_t chinch_cap;
    uint32_t dma_base;
    uint32_t num_dma_ch;
    uint32_t dma_stride;
    uint32_t max_sgl_block;
    uint32_t loader_off;
} pcie1433_dev_t;

/* Continuous Ring-Buffer Acquisition Handle */
typedef struct {
    pcie1433_dev_t *dev;
    pcie1433_acq_cfg_t cfg;
    uint32_t num_buffers;
    size_t frame_bytes;
    size_t row_bytes;
    size_t buf_stride;              /* 4096-aligned stride per frame in img_pool */
    pcie1433_dma_buf_t sgl_pool;    /* Chained circular SGL blocks */
    pcie1433_dma_buf_t img_pool;    /* Contiguous IOVA pool for num_buffers frames */
    pcie1433_dma_buf_t tail_pool;   /* Area-scan 16-byte hardware frame trailer pool */
    uint64_t completed_frames;      /* Total completed frames signaled by hardware */
    uint64_t delivered_frames;      /* Total frames returned via wait_frame */
    bool running;
} pcie1433_ring_t;

/* Discovery & Lifecycle */
int  pcie1433_find_device(char *bdf_out, size_t bdf_len, int *iommu_group_out);
int  pcie1433_open(pcie1433_dev_t *dev, const char *bdf_or_null);
void pcie1433_close(pcie1433_dev_t *dev);

/* Low-level BAR0 accessors */
uint32_t pcie1433_rd32(pcie1433_dev_t *dev, uint32_t off);
void     pcie1433_wr32(pcie1433_dev_t *dev, uint32_t off, uint32_t val);
uint8_t  pcie1433_rd8(pcie1433_dev_t *dev, uint32_t off);
void     pcie1433_wr8(pcie1433_dev_t *dev, uint32_t off, uint8_t val);

/* FPGA Bitstream Download & Health */
int  pcie1433_load_fpga_dat(pcie1433_dev_t *dev, const char *dat_path, bool force_reload);
int  pcie1433_fpga_self_test(pcie1433_dev_t *dev);
int  pcie1433_read_temp_mc(pcie1433_dev_t *dev, int *temp_millic_out);
int  pcie1433_set_pocl(pcie1433_dev_t *dev, bool enable);
uint32_t pcie1433_get_pocl_status(pcie1433_dev_t *dev);
int  pcie1433_detect_pixel_clock(pcie1433_dev_t *dev, int timeout_ms, bool *locked_out);

/* Camera Link Serial 16550A UART (BAR0 + 0x4700, 8-byte stride) */
int  pcie1433_uart_init(pcie1433_dev_t *dev, uint32_t baud_rate);
int  pcie1433_uart_write(pcie1433_dev_t *dev, const uint8_t *buf, size_t len, int timeout_ms);
int  pcie1433_uart_read(pcie1433_dev_t *dev, uint8_t *buf, size_t max_len, int timeout_ms);

/* DMA Memory Allocation (VFIO Type1 IOMMU) */
int  pcie1433_dma_alloc(pcie1433_dev_t *dev, pcie1433_dma_buf_t *buf, size_t size, uint64_t iova);
void pcie1433_dma_free(pcie1433_dev_t *dev, pcie1433_dma_buf_t *buf);

/* Acquisition Configuration Helpers */
void   pcie1433_cfg_preset(pcie1433_acq_cfg_t *cfg, pcie1433_cl_mode_t mode,
                           uint32_t width, uint32_t height, uint32_t bit_depth, uint32_t taps);
size_t pcie1433_calc_row_bytes(const pcie1433_acq_cfg_t *cfg);
size_t pcie1433_calc_frame_bytes(const pcie1433_acq_cfg_t *cfg);
void   pcie1433_unpack_8tap10bit(const uint8_t *src_packed, uint16_t *dst_u16,
                                 uint32_t width, uint32_t height, size_t src_row_bytes);

/* Single-Frame Snap & Continuous Ring-Buffer DMA Acquisition */
int  pcie1433_configure_acq(pcie1433_dev_t *dev, const pcie1433_acq_cfg_t *cfg, uint32_t frame_count);
int  pcie1433_grab_single_frame(pcie1433_dev_t *dev, const pcie1433_acq_cfg_t *cfg,
                                void *out_buf, size_t frame_bytes, int timeout_ms);

int  pcie1433_ring_start(pcie1433_dev_t *dev, pcie1433_ring_t *ring,
                         const pcie1433_acq_cfg_t *cfg, uint32_t num_buffers);
int  pcie1433_ring_wait_frame(pcie1433_ring_t *ring, int timeout_ms,
                              uint32_t *buf_idx_out, uint64_t *frame_seq_out);
const void *pcie1433_ring_buffer(const pcie1433_ring_t *ring, uint32_t buf_idx);
void pcie1433_ring_stop(pcie1433_ring_t *ring);

#ifdef __cplusplus
}
#endif

#endif /* PCIE1433_H */
