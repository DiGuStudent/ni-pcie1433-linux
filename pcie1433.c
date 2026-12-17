/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "pcie1433.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/vfio.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void sleep_us(unsigned int us) {
    struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000L };
    nanosleep(&ts, NULL);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

uint32_t pcie1433_rd32(pcie1433_dev_t *dev, uint32_t off) {
    __sync_synchronize();
    return *(volatile uint32_t *)(dev->bar0 + off);
}

void pcie1433_wr32(pcie1433_dev_t *dev, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(dev->bar0 + off) = val;
    __sync_synchronize();
}

uint8_t pcie1433_rd8(pcie1433_dev_t *dev, uint32_t off) {
    __sync_synchronize();
    return *(volatile uint8_t *)(dev->bar0 + off);
}

void pcie1433_wr8(pcie1433_dev_t *dev, uint32_t off, uint8_t val) {
    *(volatile uint8_t *)(dev->bar0 + off) = val;
    __sync_synchronize();
}

static int read_sysfs_hex(const char *path, uint32_t *out) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int rc = (fscanf(f, "%x", out) == 1) ? 0 : -1;
    fclose(f);
    return rc;
}

int pcie1433_find_device(char *bdf_out, size_t bdf_len, int *iommu_group_out) {
    DIR *dir = opendir("/sys/bus/pci/devices");
    if (!dir) return -errno;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char p[512];
        uint32_t ven = 0, dev = 0, sven = 0, sdev = 0;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", ent->d_name);
        if (read_sysfs_hex(p, &ven) != 0 || ven != NI_PCI_VENDOR_ID) continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", ent->d_name);
        if (read_sysfs_hex(p, &dev) != 0 || dev != NI_PCI_DEVICE_CHINCH) continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/subsystem_vendor", ent->d_name);
        if (read_sysfs_hex(p, &sven) != 0 || sven != NI_PCI_VENDOR_ID) continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/subsystem_device", ent->d_name);
        if (read_sysfs_hex(p, &sdev) != 0 || sdev != NI_PCI_SUBDEV_PCIE1433) continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/iommu_group", ent->d_name);
        char linkbuf[512];
        ssize_t n = readlink(p, linkbuf, sizeof(linkbuf) - 1);
        if (n <= 0) {
            closedir(dir);
            return -ENODEV;
        }
        linkbuf[n] = '\0';
        const char *base = strrchr(linkbuf, '/');
        int grp = base ? atoi(base + 1) : -1;

        if (bdf_out) snprintf(bdf_out, bdf_len, "%s", ent->d_name);
        if (iommu_group_out) *iommu_group_out = grp;
        closedir(dir);
        return 0;
    }

    closedir(dir);
    return -ENODEV;
}

static void setup_vfio_irq(pcie1433_dev_t *dev) {
    dev->irq_event_fd = -1;
    dev->irq_type = -1;

    /* Try MSI first, fallback to INTx */
    const uint32_t try_idx[2] = { VFIO_PCI_MSI_IRQ_INDEX, VFIO_PCI_INTX_IRQ_INDEX };
    const int try_type[2] = { 1, 0 };

    for (int i = 0; i < 2; i++) {
        struct vfio_irq_info info = { .argsz = sizeof(info), .index = try_idx[i] };
        if (ioctl(dev->device_fd, VFIO_DEVICE_GET_IRQ_INFO, &info) < 0 || info.count == 0)
            continue;

        int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (efd < 0) continue;

        uint8_t buf[sizeof(struct vfio_irq_set) + sizeof(int32_t)];
        struct vfio_irq_set *set = (struct vfio_irq_set *)buf;
        set->argsz = sizeof(buf);
        set->flags = VFIO_IRQ_SET_DATA_EVENTFD | VFIO_IRQ_SET_ACTION_TRIGGER;
        set->index = try_idx[i];
        set->start = 0;
        set->count = 1;
        *(int32_t *)set->data = efd;

        if (ioctl(dev->device_fd, VFIO_DEVICE_SET_IRQS, set) == 0) {
            dev->irq_event_fd = efd;
            dev->irq_type = try_type[i];
            return;
        }
        close(efd);
    }
}

static void unmask_vfio_intx(pcie1433_dev_t *dev) {
    if (dev->irq_type != 0 || dev->device_fd < 0) return;
    struct vfio_irq_set set = {
        .argsz = sizeof(set),
        .flags = VFIO_IRQ_SET_DATA_NONE | VFIO_IRQ_SET_ACTION_UNMASK,
        .index = VFIO_PCI_INTX_IRQ_INDEX,
        .start = 0,
        .count = 1,
    };
    ioctl(dev->device_fd, VFIO_DEVICE_SET_IRQS, &set);
}

int pcie1433_open(pcie1433_dev_t *dev, const char *bdf_or_null) {
    memset(dev, 0, sizeof(*dev));
    dev->container_fd = -1;
    dev->group_fd = -1;
    dev->device_fd = -1;
    dev->irq_event_fd = -1;
    dev->irq_type = -1;

    if (bdf_or_null && bdf_or_null[0]) {
        snprintf(dev->bdf, sizeof(dev->bdf), "%s", bdf_or_null);
        char p[256], linkbuf[512];
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/iommu_group", dev->bdf);
        ssize_t n = readlink(p, linkbuf, sizeof(linkbuf) - 1);
        if (n <= 0) {
            fprintf(stderr, "[pcie1433] Cannot resolve IOMMU group for %s\n", dev->bdf);
            return -ENODEV;
        }
        linkbuf[n] = '\0';
        const char *base = strrchr(linkbuf, '/');
        dev->iommu_group = base ? atoi(base + 1) : -1;
    } else {
        int rc = pcie1433_find_device(dev->bdf, sizeof(dev->bdf), &dev->iommu_group);
        if (rc < 0) {
            fprintf(stderr, "[pcie1433] No NI PCIe-1433 (1093:c4c4 subsys 1093:74b6) found\n");
            return rc;
        }
    }

    dev->container_fd = open("/dev/vfio/vfio", O_RDWR);
    if (dev->container_fd < 0) {
        perror("[pcie1433] open /dev/vfio/vfio");
        return -errno;
    }
    if (ioctl(dev->container_fd, VFIO_GET_API_VERSION) != VFIO_API_VERSION) {
        fprintf(stderr, "[pcie1433] VFIO API version mismatch\n");
        goto err;
    }
    if (!ioctl(dev->container_fd, VFIO_CHECK_EXTENSION, VFIO_TYPE1_IOMMU)) {
        fprintf(stderr, "[pcie1433] VFIO Type1 IOMMU not supported\n");
        goto err;
    }

    char gpath[64];
    snprintf(gpath, sizeof(gpath), "/dev/vfio/%d", dev->iommu_group);
    dev->group_fd = open(gpath, O_RDWR);
    if (dev->group_fd < 0) {
        fprintf(stderr, "[pcie1433] open %s failed (%s). Run sudo ./scripts/bind_vfio.sh first.\n",
                gpath, strerror(errno));
        goto err;
    }

    struct vfio_group_status gstat = { .argsz = sizeof(gstat) };
    if (ioctl(dev->group_fd, VFIO_GROUP_GET_STATUS, &gstat) < 0 ||
        !(gstat.flags & VFIO_GROUP_FLAGS_VIABLE)) {
        fprintf(stderr, "[pcie1433] VFIO group %d is not viable\n", dev->iommu_group);
        goto err;
    }

    if (ioctl(dev->group_fd, VFIO_GROUP_SET_CONTAINER, &dev->container_fd) < 0) {
        perror("[pcie1433] VFIO_GROUP_SET_CONTAINER");
        goto err;
    }
    if (ioctl(dev->container_fd, VFIO_SET_IOMMU, VFIO_TYPE1_IOMMU) < 0) {
        perror("[pcie1433] VFIO_SET_IOMMU");
        goto err;
    }

    dev->device_fd = ioctl(dev->group_fd, VFIO_GROUP_GET_DEVICE_FD, dev->bdf);
    if (dev->device_fd < 0) {
        perror("[pcie1433] VFIO_GROUP_GET_DEVICE_FD");
        goto err;
    }

    struct vfio_region_info reg = { .argsz = sizeof(reg), .index = VFIO_PCI_BAR0_REGION_INDEX };
    if (ioctl(dev->device_fd, VFIO_DEVICE_GET_REGION_INFO, &reg) < 0) {
        perror("[pcie1433] VFIO_DEVICE_GET_REGION_INFO BAR0");
        goto err;
    }
    dev->bar0_size = (size_t)reg.size;
    dev->bar0_offset = reg.offset;

    struct vfio_region_info cfg = { .argsz = sizeof(cfg), .index = VFIO_PCI_CONFIG_REGION_INDEX };
    if (ioctl(dev->device_fd, VFIO_DEVICE_GET_REGION_INFO, &cfg) < 0) {
        perror("[pcie1433] VFIO_DEVICE_GET_REGION_INFO CONFIG");
        goto err;
    }
    dev->cfg_offset = cfg.offset;

    /* Enable PCI Memory Space + Bus Master in PCI Command Register (+0x04) */
    uint16_t pci_cmd = 0;
    if (pread(dev->device_fd, &pci_cmd, sizeof(pci_cmd), (off_t)(dev->cfg_offset + 0x04)) != 2) {
        perror("[pcie1433] read PCI_COMMAND");
        goto err;
    }
    pci_cmd = (uint16_t)((pci_cmd | 0x0006u) & ~0x0400u); /* MEM | MASTER, clear INTx disable */
    if (pwrite(dev->device_fd, &pci_cmd, sizeof(pci_cmd), (off_t)(dev->cfg_offset + 0x04)) != 2) {
        perror("[pcie1433] write PCI_COMMAND");
        goto err;
    }

    void *map = mmap(NULL, dev->bar0_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     dev->device_fd, (off_t)dev->bar0_offset);
    if (map == MAP_FAILED) {
        perror("[pcie1433] mmap BAR0");
        goto err;
    }
    dev->bar0 = (volatile uint8_t *)map;

    /* Verify CHInCh PCIe bridge signature */
    uint32_t sig = pcie1433_rd32(dev, CHINCH_REG_SIGNATURE);
    if (sig != CHINCH_SIGNATURE_VALUE) {
        fprintf(stderr, "[pcie1433] Unexpected CHInCh signature: 0x%08x (expected 0x%08x)\n",
                sig, CHINCH_SIGNATURE_VALUE);
        goto err;
    }

    dev->chinch_rev    = pcie1433_rd32(dev, CHINCH_REG_REVISION);
    dev->chinch_cap    = pcie1433_rd32(dev, CHINCH_REG_CAPABILITIES);
    dev->dma_base      = pcie1433_rd32(dev, CHINCH_REG_DMA_BASE);
    dev->num_dma_ch    = 1u << ((dev->chinch_cap >> 20) & 0xFu);
    dev->dma_stride    = 1u << ((dev->chinch_cap >> 16) & 0xFu);
    dev->max_sgl_block = 1u << ((dev->chinch_cap >> 12) & 0xFu);
    dev->loader_off    = (dev->chinch_rev < 2) ? 0x6000u : 0x0440u;

    /* Reset all CHInCh DMA channels */
    for (uint32_t i = 0; i < dev->num_dma_ch; i++) {
        uint32_t ch = dev->dma_base + i * dev->dma_stride;
        pcie1433_wr32(dev, ch + CHINCH_DMA_MODE, 1);
        pcie1433_wr32(dev, ch + CHINCH_DMA_CMD, 2);
        pcie1433_wr32(dev, ch + CHINCH_DMA_CTRL0, 0);
        pcie1433_wr32(dev, ch + CHINCH_DMA_CTRL1, 0);
    }
    if (dev->chinch_cap & 0x20u) {
        uint32_t v = pcie1433_rd32(dev, CHINCH_REG_PCIE_CFG);
        pcie1433_wr32(dev, CHINCH_REG_PCIE_CFG, v | 0xC000u);
    }

    setup_vfio_irq(dev);

    /* Enable CHInCh interrupt event reporting */
    pcie1433_wr32(dev, CHINCH_REG_IRQ_MASK, 0x54000500u);
    (void)pcie1433_rd32(dev, CHINCH_REG_IRQ_MASK);

    return 0;

err:
    pcie1433_close(dev);
    return -1;
}

void pcie1433_close(pcie1433_dev_t *dev) {
    if (dev->bar0 && dev->bar0 != MAP_FAILED) {
        munmap((void *)dev->bar0, dev->bar0_size);
        dev->bar0 = NULL;
    }
    if (dev->irq_event_fd >= 0) { close(dev->irq_event_fd); dev->irq_event_fd = -1; }
    if (dev->device_fd >= 0)    { close(dev->device_fd);    dev->device_fd = -1; }
    if (dev->group_fd >= 0)     { close(dev->group_fd);     dev->group_fd = -1; }
    if (dev->container_fd >= 0) { close(dev->container_fd); dev->container_fd = -1; }
}

/* CHInCh IOBus link register helpers */
#define IOBUS_PACKED_ADDR 0x00000200u

static void iobus_write(pcie1433_dev_t *dev, uint32_t reg_idx, uint32_t val) {
    pcie1433_wr32(dev, CHINCH_REG_IOBUS_DATA, val);
    pcie1433_wr32(dev, CHINCH_REG_IOBUS_CMD, (reg_idx << 24) | IOBUS_PACKED_ADDR | 1u);
}

static uint32_t iobus_read(pcie1433_dev_t *dev, uint32_t reg_idx, int timeout_ms) {
    pcie1433_wr32(dev, CHINCH_REG_IOBUS_CMD, (reg_idx << 24) | IOBUS_PACKED_ADDR | 2u);
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    while (monotonic_ms() < deadline) {
        uint32_t st = pcie1433_rd32(dev, CHINCH_REG_IOBUS_CMD);
        if (st & 4u) {
            return pcie1433_rd32(dev, CHINCH_REG_IOBUS_DATA);
        }
        sleep_us(50);
    }
    return 0;
}

static uint32_t iobus_attach(pcie1433_dev_t *dev) {
    pcie1433_wr32(dev, CHINCH_REG_FPGA_ISOLATE, 0);
    iobus_write(dev, 0, 6);
    uint64_t dl = monotonic_ms() + 1000;
    uint32_t link_st = 0;
    while (monotonic_ms() < dl) {
        link_st = iobus_read(dev, 0, 200);
        if ((link_st & 0xF1u) == 0xF0u) break;
        sleep_us(500);
    }
    link_st = iobus_read(dev, 0, 200);
    if ((link_st & 0xF1u) == 0xF0u) {
        pcie1433_wr32(dev, CHINCH_REG_IOBUS_CTRL, 0x10u);
        /* ((((0|8)<<3 | 0)<<3 | 0)<<3 | 2)<<8 = 0x00100200 */
        pcie1433_wr32(dev, CHINCH_REG_IOBUS_CFG, 0x00100200u);
    }
    return link_st;
}

static int decompress_class_dat(const char *path, uint8_t **raw_out, size_t *len_out, uint32_t *sig_out) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror("[pcie1433] open bitstream");
        return -errno;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 256) {
        fclose(f);
        return -EINVAL;
    }
    uint8_t *src = malloc((size_t)fsz);
    if (!src) { fclose(f); return -ENOMEM; }
    if (fread(src, 1, (size_t)fsz, f) != (size_t)fsz) {
        free(src);
        fclose(f);
        return -EIO;
    }
    fclose(f);

    uint32_t xor_calc = 0xAAAAAAAAu;
    for (int i = 0; i < 63; i++) xor_calc ^= read_be32(src + i * 4);
    uint32_t xor_stored = read_be32(src + 63 * 4);
    if (xor_calc != xor_stored) {
        fprintf(stderr, "[pcie1433] %s header XOR mismatch (calc 0x%08x != 0x%08x)\n",
                path, xor_calc, xor_stored);
        free(src);
        return -EINVAL;
    }

    uint32_t uncomp_len = read_be32(src + 4);
    uint8_t esc         = (uint8_t)(read_be32(src + 8) & 0xFFu);
    uint32_t sig_id     = read_be32(src + 12);

    uint8_t *dst = malloc(uncomp_len);
    if (!dst) { free(src); return -ENOMEM; }

    size_t si = 256, di = 0;
    while (si < (size_t)fsz && di < uncomp_len) {
        uint8_t b = src[si++];
        if (b == esc) {
            if (si + 2 > (size_t)fsz) { free(src); free(dst); return -EINVAL; }
            uint8_t cnt = src[si++];
            uint8_t val = src[si++];
            for (unsigned int k = 0; k < cnt && di < uncomp_len; k++) dst[di++] = val;
        } else {
            dst[di++] = b;
        }
    }
    free(src);

    if (di != uncomp_len) {
        fprintf(stderr, "[pcie1433] RLE length mismatch (%zu != %u)\n", di, uncomp_len);
        free(dst);
        return -EINVAL;
    }
    *raw_out = dst;
    *len_out = uncomp_len;
    if (sig_out) *sig_out = sig_id;
    return 0;
}

int pcie1433_fpga_self_test(pcie1433_dev_t *dev) {
    /* FPGA scratch register + inverted readback self-test */
    pcie1433_wr32(dev, FPGA_REG_SCRATCH, 0x12345678u);
    uint32_t a = pcie1433_rd32(dev, FPGA_REG_SCRATCH);
    uint32_t b = pcie1433_rd32(dev, FPGA_REG_SCRATCH_INV);
    if (a != 0x12345678u || b != ~0x12345678u) {
        fprintf(stderr, "[pcie1433] FPGA scratch test 1 failed: 0x%08x / 0x%08x\n", a, b);
        return -EIO;
    }
    pcie1433_wr32(dev, FPGA_REG_SCRATCH, 0x90ABCDEFu);
    a = pcie1433_rd32(dev, FPGA_REG_SCRATCH);
    b = pcie1433_rd32(dev, FPGA_REG_SCRATCH_INV);
    if (a != 0x90ABCDEFu || b != ~0x90ABCDEFu) {
        fprintf(stderr, "[pcie1433] FPGA scratch test 2 failed: 0x%08x / 0x%08x\n", a, b);
        return -EIO;
    }
    return 0;
}

int pcie1433_load_fpga_dat(pcie1433_dev_t *dev, const char *dat_path, bool force_reload) {
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    uint32_t sig_id = 0;

    int rc = decompress_class_dat(dat_path, &raw, &raw_len, &sig_id);
    if (rc < 0) return rc;

    uint32_t lst = pcie1433_rd32(dev, dev->loader_off + LOADER_REG_STATUS);
    bool already_done = (lst != 0xFFFFFFFFu) && ((lst & 0x20u) != 0);
    if (already_done && !force_reload) {
        uint32_t cur_sig = pcie1433_rd32(dev, FPGA_REG_BITSTREAM_SIG);
        if (cur_sig == 0xFFFFFFFFu) {
            /* VFIO D3hot may clear CHInCh IOBus route regs while Virtex-5 remains configured */
            (void)iobus_attach(dev);
            cur_sig = pcie1433_rd32(dev, FPGA_REG_BITSTREAM_SIG);
        }
        if (cur_sig == sig_id) {
            printf("[pcie1433] FPGA already configured (sig=0x%08x), fast-attached.\n", cur_sig);
            free(raw);
            return pcie1433_fpga_self_test(dev);
        }
    }

    /* If already configured, run IOBus link shutdown sequence */
    if (already_done) {
        (void)pcie1433_rd32(dev, FPGA_REG_SCRATCH);
        iobus_write(dev, 0, 1);
        uint64_t dl = monotonic_ms() + 1000;
        while (monotonic_ms() < dl) {
            uint32_t v = iobus_read(dev, 0, 200);
            if ((v & 0xF1u) == 1u) break;
            sleep_us(500);
        }
        (void)iobus_read(dev, 0, 200);
    }

    /* Start SelectMAP FPGA configuration */
    pcie1433_wr32(dev, CHINCH_REG_FPGA_ISOLATE, 1);
    pcie1433_wr32(dev, dev->loader_off + LOADER_REG_OFFSET, 0);
    pcie1433_wr32(dev, dev->loader_off + LOADER_REG_LENGTH, (uint32_t)raw_len);
    pcie1433_wr32(dev, dev->loader_off + LOADER_REG_MODE, 1);
    pcie1433_wr32(dev, dev->loader_off + LOADER_REG_CTRL, 1);

    uint64_t dl = monotonic_ms() + 2000;
    while (monotonic_ms() < dl) {
        if (pcie1433_rd32(dev, dev->loader_off + LOADER_REG_STATUS) & 0x04u) break;
        sleep_us(200);
    }
    if (!(pcie1433_rd32(dev, dev->loader_off + LOADER_REG_STATUS) & 0x04u)) {
        pcie1433_wr32(dev, CHINCH_REG_FPGA_ISOLATE, 0);
        fprintf(stderr, "[pcie1433] FPGA loader did not assert READY (status=0x%08x)\n",
                pcie1433_rd32(dev, dev->loader_off + LOADER_REG_STATUS));
        free(raw);
        return -ETIMEDOUT;
    }

    /* Stream bitstream bytes (pace status read every 10 bytes) */
    uint64_t t0 = monotonic_ms();
    for (size_t i = 0; i < raw_len; i++) {
        if ((i % 10u) == 0u) {
            (void)pcie1433_rd32(dev, dev->loader_off + LOADER_REG_STATUS);
        }
        pcie1433_wr8(dev, dev->loader_off + LOADER_REG_DATA, raw[i]);
    }
    free(raw);

    /* Wait for DONE (bit 5) or ERROR (bit 3) */
    dl = monotonic_ms() + 2000;
    uint32_t done_st = 0;
    while (monotonic_ms() < dl) {
        done_st = pcie1433_rd32(dev, dev->loader_off + LOADER_REG_STATUS);
        if (done_st & 0x28u) break;
        sleep_us(200);
    }
    if (!(done_st & 0x20u)) {
        fprintf(stderr, "[pcie1433] FPGA download failed (loader status=0x%08x)\n", done_st);
        return -EIO;
    }

    /* Release isolate & run IOBus link startup calibration */
    uint32_t link_st = iobus_attach(dev);
    if ((link_st & 0xF1u) != 0xF0u) {
        fprintf(stderr, "[pcie1433] Warning: IOBus link status=0x%08x (expected &0xF1==0xF0)\n", link_st);
    }

    /* FPGA Soft Reset */
    pcie1433_wr32(dev, FPGA_REG_CMD, 0x80000000u);
    sleep_us(5000);

    uint32_t fpga_sig = pcie1433_rd32(dev, FPGA_REG_BITSTREAM_SIG);
    printf("[pcie1433] FPGA loaded in %llu ms! Loader=0x%02x, IOBus=0x%02x, FPGA_SIG=0x%08x (expected 0x%08x)\n",
           (unsigned long long)(monotonic_ms() - t0), done_st & 0xFFu, link_st & 0xFFu, fpga_sig, sig_id);

    return pcie1433_fpga_self_test(dev);
}

int pcie1433_read_temp_mc(pcie1433_dev_t *dev, int *temp_millic_out) {
    /* Virtex-5 SYSMON 10-bit ADC temperature conversion */
    uint32_t raw = pcie1433_rd32(dev, FPGA_REG_SYSMON_TEMP);
    if (raw == 0xFFFFFFFFu) return -EIO;
    int adc = (int)(raw & 0x3FFu);
    int temp_mc = ((adc * 503975) >> 10) - 273150;
    if (temp_millic_out) *temp_millic_out = temp_mc;
    return 0;
}

int pcie1433_set_pocl(pcie1433_dev_t *dev, bool enable) {
    uint32_t feat = pcie1433_rd32(dev, FPGA_REG_FEATURES);
    if (feat == 0xFFFFFFFFu) return -EIO;
    if (!(feat & (1u << 28))) return -ENOTSUP;
    pcie1433_wr32(dev, FPGA_REG_POCL_CTRL, enable ? 1u : 0u);
    (void)pcie1433_rd32(dev, FPGA_REG_POCL_CTRL);
    return 0;
}

uint32_t pcie1433_get_pocl_status(pcie1433_dev_t *dev) {
    return pcie1433_rd32(dev, FPGA_REG_POCL_STATUS);
}

int pcie1433_detect_pixel_clock(pcie1433_dev_t *dev, int timeout_ms, bool *locked_out) {
    /* Detect Camera Link pixel clock lock */
    uint32_t st = pcie1433_rd32(dev, FPGA_REG_CLK_STATUS);
    if (st == 0xFFFFFFFFu) {
        if (locked_out) *locked_out = false;
        return -EIO;
    }
    if (st & 2u) {
        pcie1433_wr32(dev, FPGA_REG_CLK_CTRL, 0);
    }
    pcie1433_wr32(dev, FPGA_REG_CLK_CTRL, 1);
    (void)pcie1433_rd32(dev, FPGA_REG_SCRATCH);

    uint64_t dl = monotonic_ms() + (uint64_t)timeout_ms;
    while (monotonic_ms() < dl) {
        st = pcie1433_rd32(dev, FPGA_REG_CLK_STATUS);
        if (st == 0xFFFFFFFFu) {
            if (locked_out) *locked_out = false;
            return -EIO;
        }
        if (st & 2u) break;
        sleep_us(1000);
    }
    st = pcie1433_rd32(dev, FPGA_REG_CLK_STATUS);
    pcie1433_wr32(dev, FPGA_REG_CLK_CTRL, 0);
    bool locked = (st != 0xFFFFFFFFu) && ((st & 3u) == 3u);
    if (locked_out) *locked_out = locked;
    return 0;
}

/* Camera Link Serial 16550A UART (8-byte register stride) */
static uint16_t pcie1433_baud_code(uint32_t baud) {
    switch (baud) {
        case 9600:   return 0x01;
        case 19200:  return 0x02;
        case 38400:  return 0x04;
        case 57600:  return 0x08;
        case 115200: return 0x10;
        case 230400: return 0x20;
        case 460800: return 0x40;
        case 921600: return 0x80;
        default:     return 0;
    }
}

int pcie1433_uart_init(pcie1433_dev_t *dev, uint32_t baud_rate) {
    uint16_t code = pcie1433_baud_code(baud_rate);
    if (!code) {
        fprintf(stderr, "[pcie1433] Unsupported Camera Link baud rate: %u\n", baud_rate);
        return -EINVAL;
    }
    if (pcie1433_rd32(dev, FPGA_REG_BITSTREAM_SIG) == 0xFFFFFFFFu) return -EIO;

    /* Disable UART IRQs and drain status */
    pcie1433_wr8(dev, UART_IER_DLM, 0);
    (void)pcie1433_rd8(dev, UART_IIR_FCR);
    (void)pcie1433_rd8(dev, UART_LSR);
    (void)pcie1433_rd8(dev, UART_MSR);

    /* Reset TX FIFO (0xCD) and RX FIFO (0xCB) */
    pcie1433_wr8(dev, UART_IIR_FCR, 0xCD);
    uint64_t dl = monotonic_ms() + 100;
    while (monotonic_ms() < dl && (pcie1433_rd8(dev, UART_IIR_FCR) & 0x20u)) sleep_us(100);

    pcie1433_wr8(dev, UART_IIR_FCR, 0xCB);
    dl = monotonic_ms() + 100;
    while (monotonic_ms() < dl && (pcie1433_rd8(dev, UART_IIR_FCR) & 0x10u)) sleep_us(100);

    /* Set baud rate via DLAB (LCR = 0x80) */
    pcie1433_wr8(dev, UART_LCR, 0x80);
    pcie1433_wr8(dev, UART_IER_DLM, (uint8_t)(code >> 8));
    pcie1433_wr8(dev, UART_RBR_THR_DLL, (uint8_t)(code & 0xFF));

    /* Wait for baud clock generator ready (MCR bit 7 clear) */
    dl = monotonic_ms() + 100;
    while (monotonic_ms() < dl && (pcie1433_rd8(dev, UART_MCR) & 0x80u)) sleep_us(100);

    /* Set MCR (DTR/RTS high = 0x03) and LCR = 8N1 (0x03) */
    pcie1433_wr8(dev, UART_MCR, 0x03);
    pcie1433_wr8(dev, UART_LCR, 0x00);
    pcie1433_wr8(dev, UART_LCR, 0x03);
    return 0;
}

int pcie1433_uart_write(pcie1433_dev_t *dev, const uint8_t *buf, size_t len, int timeout_ms) {
    uint64_t dl = monotonic_ms() + (uint64_t)timeout_ms;
    size_t sent = 0;
    while (sent < len) {
        uint8_t lsr = pcie1433_rd8(dev, UART_LSR);
        if (lsr == 0xFFu) return -EIO;
        if (lsr & 0x20u) {
            pcie1433_wr8(dev, UART_RBR_THR_DLL, buf[sent++]);
        } else {
            if (monotonic_ms() >= dl) return -ETIMEDOUT;
            sleep_us(50);
        }
    }
    return (int)sent;
}

int pcie1433_uart_read(pcie1433_dev_t *dev, uint8_t *buf, size_t max_len, int timeout_ms) {
    uint64_t dl = monotonic_ms() + (uint64_t)timeout_ms;
    size_t got = 0;
    while (got < max_len) {
        uint8_t lsr = pcie1433_rd8(dev, UART_LSR);
        if (lsr == 0xFFu) return -EIO;
        if (lsr & 0x01u) {
            buf[got++] = pcie1433_rd8(dev, UART_RBR_THR_DLL);
        } else {
            if (got > 0) {
                sleep_us(2000);
                if (!(pcie1433_rd8(dev, UART_LSR) & 0x01u)) break;
            }
            if (monotonic_ms() >= dl) break;
            sleep_us(100);
        }
    }
    return (int)got;
}

/* VFIO Type1 IOMMU DMA Allocation
 * Note: do NOT pass MAP_LOCKED here; VFIO_IOMMU_MAP_DMA pins pages itself,
 * and MAP_LOCKED would double-count them against RLIMIT_MEMLOCK.
 */
int pcie1433_dma_alloc(pcie1433_dev_t *dev, pcie1433_dma_buf_t *buf, size_t size, uint64_t iova) {
    size_t aligned = (size + 4095u) & ~4095u;
    if (aligned == 0) aligned = 4096;
    void *mem = mmap(NULL, aligned, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        perror("[pcie1433] mmap dma buf");
        return -errno;
    }
    memset(mem, 0, aligned);

    struct vfio_iommu_type1_dma_map map = {
        .argsz = sizeof(map),
        .flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE,
        .vaddr = (uint64_t)(uintptr_t)mem,
        .iova  = iova,
        .size  = aligned,
    };
    if (ioctl(dev->container_fd, VFIO_IOMMU_MAP_DMA, &map) < 0) {
        perror("[pcie1433] VFIO_IOMMU_MAP_DMA");
        munmap(mem, aligned);
        return -errno;
    }

    buf->vaddr = mem;
    buf->iova  = iova;
    buf->size  = aligned;
    return 0;
}

void pcie1433_dma_free(pcie1433_dev_t *dev, pcie1433_dma_buf_t *buf) {
    if (!buf->vaddr) return;
    struct vfio_iommu_type1_dma_unmap unmap = {
        .argsz = sizeof(unmap),
        .iova  = buf->iova,
        .size  = buf->size,
    };
    ioctl(dev->container_fd, VFIO_IOMMU_UNMAP_DMA, &unmap);
    munmap(buf->vaddr, buf->size);
    memset(buf, 0, sizeof(*buf));
}

/* Compute hardware ROI window geometry
 * Note: PCIe-1433 (Class07.dat) outputs unpacked 16-bit LE for >8-bit depths
 * and 32-bit RGBX (num_phantom=1) for 24-bit RGB.
 */
static void compute_roi_regs(const pcie1433_acq_cfg_t *cfg,
                             uint32_t *y_start_out, uint32_t *y_len_out,
                             uint32_t *x_start_qw_out, uint32_t *x_len_qw_out,
                             uint32_t *x_pre_pad_out, uint32_t *x_post_pad_out) {
    uint32_t left   = cfg->roi_left;
    uint32_t top    = cfg->roi_top;
    uint32_t roi_w  = cfg->roi_width  ? cfg->roi_width  : cfg->width;
    uint32_t roi_h  = cfg->roi_height ? cfg->roi_height : cfg->height;
    uint32_t comps  = cfg->num_components + cfg->num_phantom;
    if (comps == 3 && cfg->bits_per_comp == 8) comps = 4; /* Class07 packs RGB24 -> RGBX32 */
    uint32_t bpp_bytes = comps * ((cfg->bits_per_comp + 7u) / 8u);
    if (bpp_bytes == 0) bpp_bytes = 1;

    uint32_t start_b = left * bpp_bytes;
    uint32_t end_b   = (left + roi_w) * bpp_bytes - 1u;

    *y_start_out    = top;
    *y_len_out      = roi_h;
    *x_start_qw_out = start_b >> 3;
    *x_len_qw_out   = (end_b >> 3) - (start_b >> 3) + 1u;
    *x_pre_pad_out  = start_b & 7u;
    *x_post_pad_out = 7u - (end_b & 7u);
}

size_t pcie1433_calc_row_bytes(const pcie1433_acq_cfg_t *cfg) {
    uint32_t ys, yl, xs, xl, pre, post;
    compute_roi_regs(cfg, &ys, &yl, &xs, &xl, &pre, &post);
    return (size_t)xl * 8u;
}

size_t pcie1433_calc_frame_bytes(const pcie1433_acq_cfg_t *cfg) {
    uint32_t ys, yl, xs, xl, pre, post;
    compute_roi_regs(cfg, &ys, &yl, &xs, &xl, &pre, &post);
    return (size_t)xl * 8u * (size_t)yl;
}

void pcie1433_unpack_8tap10bit(const uint8_t *src_packed, uint16_t *dst_u16,
                               uint32_t width, uint32_t height, size_t src_row_bytes) {
    /* Unpack packed 10-bit little-endian stream (10 bytes -> 8 pixels) into uint16_t */
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *row = src_packed + (size_t)y * src_row_bytes;
        uint16_t *out = dst_u16 + (size_t)y * width;
        uint32_t x = 0;
        for (size_t bi = 0; x < width && bi + 10 <= src_row_bytes; bi += 10) {
            /* 80 bits = 8 x 10-bit pixels packed LSB-first across 10 bytes */
            uint64_t lo = 0;
            memcpy(&lo, row + bi, 8);
            uint32_t hi = (uint32_t)row[bi + 8] | ((uint32_t)row[bi + 9] << 8);
            uint16_t px[8];
            px[0] = (uint16_t)( lo        & 0x3FFu);
            px[1] = (uint16_t)((lo >> 10) & 0x3FFu);
            px[2] = (uint16_t)((lo >> 20) & 0x3FFu);
            px[3] = (uint16_t)((lo >> 30) & 0x3FFu);
            px[4] = (uint16_t)((lo >> 40) & 0x3FFu);
            px[5] = (uint16_t)((lo >> 50) & 0x3FFu);
            px[6] = (uint16_t)(((lo >> 60) | ((uint64_t)hi << 4)) & 0x3FFu);
            px[7] = (uint16_t)((hi >> 6)  & 0x3FFu);
            for (int k = 0; k < 8 && x < width; k++) out[x++] = px[k];
        }
    }
}

void pcie1433_cfg_preset(pcie1433_acq_cfg_t *cfg, pcie1433_cl_mode_t mode,
                         uint32_t width, uint32_t height, uint32_t bit_depth, uint32_t taps) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->cl_mode        = mode;
    cfg->bit_mapping    = CL_BITMAP_STANDARD;
    cfg->width          = width;
    cfg->height         = height;
    cfg->roi_left       = 0;
    cfg->roi_top        = 0;
    cfg->roi_width      = width;
    cfg->roi_height     = height;
    cfg->bit_depth      = bit_depth;
    cfg->bits_per_comp  = bit_depth;
    cfg->num_components = 1;
    cfg->num_phantom    = 0;
    cfg->num_taps       = taps;
    if (bit_depth > 8 && taps == 8) {
        /* Class07.dat requires x_zones >= 2 (<= 4 taps/zone) for 8-tap 10-bit */
        cfg->x_zones        = 2;
        cfg->taps_per_x_zone = 4;
    } else {
        cfg->x_zones        = 1;
        cfg->taps_per_x_zone = taps;
    }
    cfg->y_zones        = 1;
    cfg->taps_per_y_zone = 1;
    cfg->x_extractor    = 0; /* Left */
    cfg->y_extractor    = 0; /* Top */
    cfg->time_slots     = 1;
    cfg->dval_mode      = 1;
    cfg->fval_high_true = true;
    cfg->lval_high_true = true;
    cfg->dval_high_true = true;
    cfg->linescan       = false;
    cfg->continuous     = false;
    cfg->fast_rearm     = false;
    cfg->test_image     = CL_TEST_NONE;
    cfg->test_frame_blanking = 100;
    cfg->test_line_blanking  = 100;
}

static int wait_fpga_idle(pcie1433_dev_t *dev, int timeout_ms) {
    uint64_t dl = monotonic_ms() + (uint64_t)timeout_ms;
    while (monotonic_ms() < dl) {
        if ((pcie1433_rd32(dev, FPGA_REG_BUSY) & 1u) == 0u) return 0;
        sleep_us(200);
    }
    return -ETIMEDOUT;
}

int pcie1433_configure_acq(pcie1433_dev_t *dev, const pcie1433_acq_cfg_t *cfg, uint32_t frame_count) {
    /* Program Camera Link acquisition & ROI registers */
    pcie1433_wr32(dev, FPGA_REG_CMD, 0x40000000u);
    (void)pcie1433_rd32(dev, FPGA_REG_SCRATCH);
    if (wait_fpga_idle(dev, 200) < 0) {
        fprintf(stderr, "[pcie1433] Timeout waiting for FPGA idle (0x4140=0x%08x)\n",
                pcie1433_rd32(dev, FPGA_REG_BUSY));
        return -ETIMEDOUT;
    }

    bool need_y = (cfg->cl_mode == CL_MODE_MED || cfg->cl_mode == CL_MODE_FULL || cfg->cl_mode == CL_MODE_80BIT);
    bool need_z = (cfg->cl_mode == CL_MODE_FULL || cfg->cl_mode == CL_MODE_80BIT);

    bool fast_rearm = cfg->fast_rearm || (cfg->linescan && cfg->continuous);
    uint32_t reg50 = ((fast_rearm ? 0u : 1u) << 7)
                   | ((cfg->continuous ? 1u : 0u) << 6)
                   | ((need_z ? 1u : 0u) << 5)
                   | ((need_y ? 1u : 0u) << 4)
                   | (cfg->linescan ? 1u : 0u);
    pcie1433_wr32(dev, FPGA_REG_ACQ_MODE, reg50);
    pcie1433_wr32(dev, FPGA_REG_ACQ_COUNT, frame_count);

    uint32_t reg70 = ((cfg->bit_mapping & 0xFu) << 28)
                   | ((cfg->time_slots  & 0xFu) << 24)
                   | ((cfg->bit_depth   & 0xFFu) << 16)
                   | ((cfg->num_taps    & 0xFFu) << 8)
                   | ((cfg->dval_mode   & 0xFu) << 4)
                   | 0x08u
                   | ((cfg->dval_high_true ? 1u : 0u) << 2)
                   | ((cfg->lval_high_true ? 1u : 0u) << 1)
                   | ((cfg->fval_high_true ? 1u : 0u) << 0);
    pcie1433_wr32(dev, FPGA_REG_CL_CONFIG, reg70);

    uint32_t reg78 = ((cfg->x_extractor & 0x7u) << 16)
                   | ((cfg->taps_per_x_zone & 0xFFu) << 8)
                   | (cfg->x_zones & 0xFFu);
    pcie1433_wr32(dev, FPGA_REG_TAP_X, reg78);

    uint32_t reg80 = ((cfg->y_extractor & 0x1u) << 16)
                   | ((cfg->taps_per_y_zone & 0xFFu) << 8)
                   | (cfg->y_zones & 0xFFu);
    pcie1433_wr32(dev, FPGA_REG_TAP_Y, reg80);

    uint32_t reg3e8 = ((((cfg->num_phantom & 0xFu) << 4) | (cfg->num_components & 0xFu)) << 8)
                    | (cfg->bits_per_comp & 0xFFu);
    pcie1433_wr32(dev, FPGA_REG_PIXEL_PACK, reg3e8);

    /* Hardware ROI / Acquisition Window */
    uint32_t y_start, y_len, x_start_qw, x_len_qw, x_pre_pad, x_post_pad;
    compute_roi_regs(cfg, &y_start, &y_len, &x_start_qw, &x_len_qw, &x_pre_pad, &x_post_pad);
    uint32_t reg_c0 = (((x_pre_pad & 0xFu) << 4) | (x_post_pad & 0xFu)) << 8
                    | (x_pre_pad  ? 0x10u : 0u)
                    | (x_post_pad ? 0x01u : 0u);
    pcie1433_wr32(dev, FPGA_REG_ROI_Y_START, y_start);
    /* In continuous linescan mode, Y_LEN=0 streams lines continuously with zero inter-frame gap;
     * CHInCh circular SGL slices the line stream cleanly into height-line frames. */
    pcie1433_wr32(dev, FPGA_REG_ROI_Y_LEN,   (cfg->linescan && cfg->continuous) ? 0u : y_len);
    pcie1433_wr32(dev, FPGA_REG_ROI_X_START, x_start_qw);
    pcie1433_wr32(dev, FPGA_REG_ROI_X_LEN,   x_len_qw);
    pcie1433_wr32(dev, FPGA_REG_ROI_X_PAD,   reg_c0);

    /* Free-run encoder/trigger defaults */
    pcie1433_wr32(dev, FPGA_REG_ENC_CTRL, 0);

    /* Active taps mask: zone 0 active -> bit 0 cleared (0xFE) */
    uint32_t total_ytaps = cfg->y_zones * cfg->taps_per_y_zone;
    uint32_t total_xtaps = cfg->x_zones * cfg->taps_per_x_zone;
    pcie1433_wr32(dev, FPGA_REG_TAP_MASK, (total_ytaps << 16) | 0x00FEu);
    pcie1433_wr32(dev, FPGA_REG_TRIG_ROUTE, 0);

    /* Built-in hardware test image generator or real camera */
    if (cfg->test_image == CL_TEST_NONE) {
        pcie1433_wr32(dev, FPGA_REG_TEST_CTRL, 0);
    } else {
        uint32_t y_lines = (cfg->height + total_ytaps - 1u) / total_ytaps;
        uint32_t x_clks  = (cfg->width  + total_xtaps - 1u) / total_xtaps;
        pcie1433_wr32(dev, FPGA_REG_TEST_Y, (y_lines << 16) | (cfg->test_frame_blanking & 0xFFFFu));
        pcie1433_wr32(dev, FPGA_REG_TEST_X, (x_clks  << 16) | (cfg->test_line_blanking  & 0xFFFFu));
        uint32_t mode_code = (uint32_t)(cfg->test_image - 1); /* hardware test pattern selector */
        pcie1433_wr32(dev, FPGA_REG_TEST_CTRL, mode_code | (cfg->fval_high_true ? 0x20u : 0u) | 0x10u);
    }

    pcie1433_wr32(dev, FPGA_REG_PACK_EXTRA, 0x0800u);
    pcie1433_wr32(dev, FPGA_REG_TRIG_ENABLE, 0);
    return 0;
}

/* Multi-block Chained CHInCh SGL Builder */
typedef struct {
    uint8_t *pool_vaddr;
    uint64_t pool_iova;
    size_t   pool_bytes;
    uint32_t blk_cap;               /* dev->max_sgl_block (512 B) */
    uint32_t num_blocks;
    uint32_t cur_blk;
    uint32_t cur_pos;               /* byte offset within cur_blk */
    uint32_t blk0_size;             /* final byte size of block 0 */
} sgl_chain_t;

static void sgl_init_block(sgl_chain_t *sc, uint32_t idx) {
    uint8_t *blk = sc->pool_vaddr + (size_t)idx * sc->blk_cap;
    memset(blk, 0, sc->blk_cap);
    struct chinch_sgl_header *hdr = (struct chinch_sgl_header *)blk;
    hdr->next_block_size = 0;
    hdr->flags = 0x80000000u; /* terminal until linked */
    hdr->next_block_phys_addr = 0;
}

static int sgl_init(sgl_chain_t *sc, const pcie1433_dma_buf_t *pool, uint32_t blk_cap) {
    sc->pool_vaddr = (uint8_t *)pool->vaddr;
    sc->pool_iova  = pool->iova;
    sc->pool_bytes = pool->size;
    sc->blk_cap    = blk_cap;
    sc->num_blocks = 1;
    sc->cur_blk    = 0;
    sc->cur_pos    = sizeof(struct chinch_sgl_header);
    sc->blk0_size  = sizeof(struct chinch_sgl_header);
    if (pool->size < blk_cap) return -ENOMEM;
    sgl_init_block(sc, 0);
    return 0;
}

static void sgl_update_prev_link(sgl_chain_t *sc) {
    if (sc->cur_blk == 0) {
        sc->blk0_size = sc->cur_pos;
        return;
    }
    uint8_t *prev = sc->pool_vaddr + (size_t)(sc->cur_blk - 1u) * sc->blk_cap;
    struct chinch_sgl_header *phdr = (struct chinch_sgl_header *)prev;
    phdr->next_block_size = sc->cur_pos;
    phdr->flags &= ~0x80000000u;
    phdr->next_block_phys_addr = sc->pool_iova + (uint64_t)sc->cur_blk * sc->blk_cap;
}

static int sgl_ensure_space(sgl_chain_t *sc, uint32_t need) {
    if (sc->cur_pos + need <= sc->blk_cap) return 0;
    uint32_t next_blk = sc->cur_blk + 1u;
    if ((size_t)(next_blk + 1u) * sc->blk_cap > sc->pool_bytes) return -ENOMEM;
    sgl_init_block(sc, next_blk);
    sc->cur_blk = next_blk;
    sc->num_blocks = next_blk + 1u;
    sc->cur_pos = sizeof(struct chinch_sgl_header);
    sgl_update_prev_link(sc);
    return 0;
}

static int sgl_add_data(sgl_chain_t *sc, uint64_t dst_iova, uint32_t bytes) {
    if (sgl_ensure_space(sc, sizeof(struct chinch_sgl_data_desc)) < 0) return -ENOMEM;
    uint8_t *blk = sc->pool_vaddr + (size_t)sc->cur_blk * sc->blk_cap;
    struct chinch_sgl_data_desc *d = (struct chinch_sgl_data_desc *)(blk + sc->cur_pos);
    d->transfer_bytes = bytes;
    d->flags = 0;
    d->dst_phys_addr = dst_iova;
    sc->cur_pos += sizeof(*d);
    sgl_update_prev_link(sc);
    return 0;
}

static int sgl_add_regwrite32(sgl_chain_t *sc, uint32_t bar0_off, uint32_t value) {
    if (sgl_ensure_space(sc, sizeof(struct chinch_sgl_regwrite_desc)) < 0) return -ENOMEM;
    uint8_t *blk = sc->pool_vaddr + (size_t)sc->cur_blk * sc->blk_cap;
    struct chinch_sgl_regwrite_desc *rw = (struct chinch_sgl_regwrite_desc *)(blk + sc->cur_pos);
    rw->write_value = value;
    rw->cmd_and_offset = 0x90000000u | (bar0_off & 0x07FFFFFFu);
    sc->cur_pos += sizeof(*rw);
    sgl_update_prev_link(sc);
    return 0;
}

static void sgl_close_loop(sgl_chain_t *sc) {
    /* Link last SGL block back to block 0 for circular ring streaming */
    uint8_t *last = sc->pool_vaddr + (size_t)sc->cur_blk * sc->blk_cap;
    struct chinch_sgl_header *lhdr = (struct chinch_sgl_header *)last;
    lhdr->next_block_size = sc->blk0_size;
    lhdr->flags &= ~0x80000000u;
    lhdr->next_block_phys_addr = sc->pool_iova;
}

/* Estimate required SGL pool bytes for N frames of frame_bytes each (64 KiB chunks) */
static size_t estimate_sgl_pool_bytes(uint32_t max_sgl_block, uint32_t num_frames, size_t frame_bytes) {
    size_t chunks_per_frame = (frame_bytes + 0xFFFFu) / 0x10000u;
    size_t desc_bytes_per_frame = (chunks_per_frame + 1u) * sizeof(struct chinch_sgl_data_desc)
                                + 2u * sizeof(struct chinch_sgl_regwrite_desc);
    size_t usable_per_blk = max_sgl_block - sizeof(struct chinch_sgl_header) - 16u;
    size_t total_blocks = ((num_frames * desc_bytes_per_frame) + usable_per_blk - 1u) / usable_per_blk + 4u;
    return total_blocks * max_sgl_block;
}

/* Wait & drain CHInCh IRQ Event FIFO for DMA channel 0 completions */
static uint32_t poll_chinch_ch0_completions(pcie1433_dev_t *dev, int wait_ms) {
    uint32_t total = 0;

    /* Fast path: drain any already-queued events without syscalls */
    for (;;) {
        uint32_t ev = pcie1433_rd32(dev, CHINCH_REG_IRQ_EVENT);
        if (ev == 0xFFFFFFFFu || !(ev & 0x80000000u)) break;
        if (ev & 0x20000000u) {
            uint32_t fst = pcie1433_rd32(dev, FPGA_REG_IRQ_STATUS);
            if (fst & 0x04u) pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x08u);
            if (fst & 0x40u) pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x80u);
        } else if ((ev & 0x10000000u) && ((ev & 0x3FFFu) == 0u)) {
            if (ev & 0x01000000u) {
                uint32_t cnt = (ev >> 16) & 0xFFu;
                total += cnt ? cnt : 1u;
            }
        } else if (!(ev & 0x10000000u) && (ev & 0x01000000u)) {
            uint32_t cnt = (ev >> 16) & 0xFFu;
            total += cnt ? cnt : 1u;
        }
        if (!(ev & 0x40000000u)) break;
    }
    if (total > 0 || wait_ms <= 0) return total;

    /* Wait with VFIO eventfd (low CPU) + bounded poll slice */
    if (dev->irq_event_fd >= 0) {
        struct pollfd pfd = { .fd = dev->irq_event_fd, .events = POLLIN };
        int slice = (wait_ms > 2) ? 2 : wait_ms;
        if (poll(&pfd, 1, slice) > 0) {
            uint64_t val = 0;
            ssize_t r = read(dev->irq_event_fd, &val, sizeof(val));
            (void)r;
            unmask_vfio_intx(dev);
        }
    } else {
        sleep_us(wait_ms > 1 ? 200 : 50);
    }

    /* Drain after wakeup */
    for (;;) {
        uint32_t ev = pcie1433_rd32(dev, CHINCH_REG_IRQ_EVENT);
        if (ev == 0xFFFFFFFFu || !(ev & 0x80000000u)) break;
        if (ev & 0x20000000u) {
            uint32_t fst = pcie1433_rd32(dev, FPGA_REG_IRQ_STATUS);
            if (fst & 0x04u) pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x08u);
            if (fst & 0x40u) pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x80u);
        } else if ((ev & 0x10000000u) && ((ev & 0x3FFFu) == 0u)) {
            if (ev & 0x01000000u) {
                uint32_t cnt = (ev >> 16) & 0xFFu;
                total += cnt ? cnt : 1u;
            }
        } else if (!(ev & 0x10000000u) && (ev & 0x01000000u)) {
            uint32_t cnt = (ev >> 16) & 0xFFu;
            total += cnt ? cnt : 1u;
        }
        if (!(ev & 0x40000000u)) break;
    }
    return total;
}

int pcie1433_grab_single_frame(pcie1433_dev_t *dev, const pcie1433_acq_cfg_t *cfg,
                               void *out_buf, size_t frame_bytes, int timeout_ms) {
    pcie1433_dma_buf_t sgl_buf = {0}, img_buf = {0}, tail_buf = {0};
    int rc = -1;
    uint32_t ch = dev->dma_base; /* DMA channel 0 */
    size_t sgl_bytes = estimate_sgl_pool_bytes(dev->max_sgl_block, 1, frame_bytes);

    if (pcie1433_dma_alloc(dev, &sgl_buf,  sgl_bytes,   0x10000000ULL) < 0) goto cleanup;
    if (pcie1433_dma_alloc(dev, &img_buf,  frame_bytes, 0x20000000ULL) < 0) goto cleanup;
    if (pcie1433_dma_alloc(dev, &tail_buf, 4096,        0x08000000ULL) < 0) goto cleanup;

    pcie1433_acq_cfg_t snap_cfg = *cfg;
    snap_cfg.continuous = false;
    if (pcie1433_configure_acq(dev, &snap_cfg, 1) < 0) goto cleanup;

    /* Build multi-block CHInCh SGL */
    sgl_chain_t sc;
    if (sgl_init(&sc, &sgl_buf, dev->max_sgl_block) < 0) goto cleanup;

    size_t rem = frame_bytes;
    uint64_t cur_iova = img_buf.iova;
    while (rem > 0) {
        uint32_t chunk = (rem > 0x10000u) ? 0x10000u : (uint32_t)rem;
        if (sgl_add_data(&sc, cur_iova, chunk) < 0) goto cleanup;
        cur_iova += chunk;
        rem -= chunk;
    }
    /* Area-scan appends a 16-byte FPGA trailer (8B status + 8B frame counter); linescan appends 0 bytes */
    if (!snap_cfg.linescan) {
        if (sgl_add_data(&sc, tail_buf.iova, 16) < 0) goto cleanup;
    }
    /* Completion reg-writes: ch+0x58 = 0x01000000, BAR0+0x5C = 0x01000000 */
    if (sgl_add_regwrite32(&sc, ch + CHINCH_DMA_CMD, 0x01000000u) < 0) goto cleanup;
    if (sgl_add_regwrite32(&sc, CHINCH_REG_IRQ_MASK, 0x01000000u) < 0) goto cleanup;

    /* Drain stale CHInCh IRQ events */
    for (int i = 0; i < 64; i++) {
        uint32_t ev = pcie1433_rd32(dev, CHINCH_REG_IRQ_EVENT);
        if (ev == 0xFFFFFFFFu || !(ev & 0x40000000u)) break;
    }

    /* Program CHInCh DMA Channel 0 */
    uint32_t mode = pcie1433_rd32(dev, ch + CHINCH_DMA_MODE);
    pcie1433_wr32(dev, ch + CHINCH_DMA_MODE, (mode & ~3u) | 2u | 0x04000000u);
    pcie1433_wr32(dev, ch + CHINCH_DMA_SGL_ADDR_LO, (uint32_t)(sgl_buf.iova & 0xFFFFFFFFu));
    pcie1433_wr32(dev, ch + CHINCH_DMA_SGL_ADDR_HI, (uint32_t)(sgl_buf.iova >> 32));
    pcie1433_wr32(dev, ch + CHINCH_DMA_SGL_SIZE, sc.blk0_size);
    (void)pcie1433_rd32(dev, CHINCH_REG_SIGNATURE);

    pcie1433_wr32(dev, CHINCH_REG_IRQ_MASK, 0xA0000000u);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x100u);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x40u);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x10u);

    /* Start DMA channel 0, then start FPGA acquisition */
    pcie1433_wr32(dev, ch + CHINCH_DMA_CMD, 5u);
    (void)pcie1433_rd32(dev, ch + CHINCH_DMA_STATUS);
    sleep_us(500);

    pcie1433_wr32(dev, FPGA_REG_CLK_CTRL, 0x100u);
    (void)pcie1433_rd32(dev, FPGA_REG_CLK_CTRL);
    pcie1433_wr32(dev, FPGA_REG_CMD, 1u);
    (void)pcie1433_rd32(dev, FPGA_REG_SCRATCH);

    uint64_t dl = monotonic_ms() + (uint64_t)timeout_ms;
    bool done = false;
    while (monotonic_ms() < dl) {
        int rem_ms = (int)(dl - monotonic_ms());
        if (poll_chinch_ch0_completions(dev, rem_ms > 0 ? rem_ms : 1) > 0) {
            done = true;
            break;
        }
    }

    uint32_t dma_st_pre = pcie1433_rd32(dev, ch + CHINCH_DMA_STATUS);

    /* Stop DMA & FPGA cleanly */
    pcie1433_wr32(dev, ch + CHINCH_DMA_CMD, 2u);
    (void)pcie1433_rd32(dev, ch + CHINCH_DMA_CMD);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x200u);
    pcie1433_wr32(dev, FPGA_REG_CMD, 0x40000000u);
    pcie1433_wr32(dev, FPGA_REG_CLK_CTRL, 0);

    if (!done) {
        fprintf(stderr, "[pcie1433] Grab timeout! DMA_ST=0x%08x FPGA_ERR=0x%08x FPGA_IRQ=0x%08x\n",
                dma_st_pre, pcie1433_rd32(dev, FPGA_REG_ERR_STATUS),
                pcie1433_rd32(dev, FPGA_REG_IRQ_STATUS));
        rc = -ETIMEDOUT;
        goto cleanup;
    }

    memcpy(out_buf, img_buf.vaddr, frame_bytes);
    rc = 0;

cleanup:
    pcie1433_dma_free(dev, &tail_buf);
    pcie1433_dma_free(dev, &img_buf);
    pcie1433_dma_free(dev, &sgl_buf);
    return rc;
}

/* Continuous Circular Ring-Buffer Streaming API */
int pcie1433_ring_start(pcie1433_dev_t *dev, pcie1433_ring_t *ring,
                        const pcie1433_acq_cfg_t *cfg, uint32_t num_buffers) {
    if (!dev || !ring || !cfg || num_buffers < 2) return -EINVAL;
    memset(ring, 0, sizeof(*ring));
    ring->dev = dev;
    ring->cfg = *cfg;
    ring->cfg.continuous = true;
    ring->num_buffers = num_buffers;
    ring->row_bytes   = pcie1433_calc_row_bytes(&ring->cfg);
    ring->frame_bytes = pcie1433_calc_frame_bytes(&ring->cfg);
    ring->buf_stride  = (ring->frame_bytes + 4095u) & ~4095u;

    size_t sgl_bytes  = estimate_sgl_pool_bytes(dev->max_sgl_block, num_buffers, ring->frame_bytes);
    size_t img_bytes  = ring->buf_stride * (size_t)num_buffers;
    size_t tail_bytes = (size_t)num_buffers * 64u;
    if (tail_bytes < 4096) tail_bytes = 4096;

    /* Separate non-overlapping IOVA ranges */
    if (pcie1433_dma_alloc(dev, &ring->tail_pool, tail_bytes, 0x08000000ULL) < 0) goto err;
    if (pcie1433_dma_alloc(dev, &ring->sgl_pool,  sgl_bytes,  0x10000000ULL) < 0) goto err;
    if (pcie1433_dma_alloc(dev, &ring->img_pool,  img_bytes,  0x40000000ULL) < 0) goto err;

    /* Configure FPGA for continuous streaming (frame_count = 0) */
    if (pcie1433_configure_acq(dev, &ring->cfg, 0) < 0) goto err;

    /* Build circular multi-block SGL spanning all num_buffers frames */
    uint32_t ch = dev->dma_base;
    sgl_chain_t sc;
    if (sgl_init(&sc, &ring->sgl_pool, dev->max_sgl_block) < 0) goto err;

    for (uint32_t i = 0; i < num_buffers; i++) {
        size_t rem = ring->frame_bytes;
        uint64_t cur_iova = ring->img_pool.iova + (uint64_t)i * ring->buf_stride;
        while (rem > 0) {
            uint32_t chunk = (rem > 0x10000u) ? 0x10000u : (uint32_t)rem;
            if (sgl_add_data(&sc, cur_iova, chunk) < 0) goto err;
            cur_iova += chunk;
            rem -= chunk;
        }
        /* Area-scan appends a 16-byte FPGA trailer (8B status + 8B frame counter); linescan appends 0 bytes */
        if (!ring->cfg.linescan) {
            if (sgl_add_data(&sc, ring->tail_pool.iova + (uint64_t)i * 64u, 16) < 0) goto err;
        }
        /* Per-frame CHInCh completion event (ch+0x58 = 0x01000000; 0x5C = 0x01000000) */
        if (sgl_add_regwrite32(&sc, ch + CHINCH_DMA_CMD, 0x01000000u) < 0) goto err;
        if (sgl_add_regwrite32(&sc, CHINCH_REG_IRQ_MASK, 0x01000000u) < 0) goto err;
    }
    sgl_close_loop(&sc);

    /* Drain stale CHInCh IRQ events */
    for (int i = 0; i < 64; i++) {
        uint32_t ev = pcie1433_rd32(dev, CHINCH_REG_IRQ_EVENT);
        if (ev == 0xFFFFFFFFu || !(ev & 0x40000000u)) break;
    }

    /* Program CHInCh DMA Channel 0 (use BAR0+0x5C 0xA0000000 event path matching PCIe-1433) */
    uint32_t mode = pcie1433_rd32(dev, ch + CHINCH_DMA_MODE);
    pcie1433_wr32(dev, ch + CHINCH_DMA_MODE, (mode & ~3u) | 2u);
    pcie1433_wr32(dev, ch + CHINCH_DMA_SGL_ADDR_LO, (uint32_t)(ring->sgl_pool.iova & 0xFFFFFFFFu));
    pcie1433_wr32(dev, ch + CHINCH_DMA_SGL_ADDR_HI, (uint32_t)(ring->sgl_pool.iova >> 32));
    pcie1433_wr32(dev, ch + CHINCH_DMA_SGL_SIZE, sc.blk0_size);
    (void)pcie1433_rd32(dev, CHINCH_REG_SIGNATURE);

    pcie1433_wr32(dev, CHINCH_REG_IRQ_MASK, 0xA0000000u);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x100u);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x40u);
    pcie1433_wr32(dev, FPGA_REG_IRQ_CTRL, 0x10u);

    /* Start DMA channel 0, then start FPGA continuous acquisition */
    pcie1433_wr32(dev, ch + CHINCH_DMA_CMD, 5u);
    (void)pcie1433_rd32(dev, ch + CHINCH_DMA_STATUS);
    sleep_us(500);

    pcie1433_wr32(dev, FPGA_REG_CLK_CTRL, 0x100u);
    (void)pcie1433_rd32(dev, FPGA_REG_CLK_CTRL);
    pcie1433_wr32(dev, FPGA_REG_CMD, 1u);
    (void)pcie1433_rd32(dev, FPGA_REG_SCRATCH);

    ring->running = true;
    return 0;

err:
    pcie1433_ring_stop(ring);
    return -1;
}

int pcie1433_ring_wait_frame(pcie1433_ring_t *ring, int timeout_ms,
                             uint32_t *buf_idx_out, uint64_t *frame_seq_out) {
    if (!ring || !ring->running) return -EINVAL;

    uint64_t dl = monotonic_ms() + (uint64_t)timeout_ms;
    while (ring->delivered_frames >= ring->completed_frames) {
        int rem_ms = (int)(dl - monotonic_ms());
        uint32_t n = poll_chinch_ch0_completions(ring->dev, rem_ms > 0 ? rem_ms : 0);
        ring->completed_frames += n;
        if (ring->delivered_frames < ring->completed_frames) break;
        if (monotonic_ms() >= dl) return -ETIMEDOUT;
    }

    /* Always deliver the latest completed frame (or sequential if keeping up) */
    uint64_t seq = ring->delivered_frames;
    /* If producer lapped us by >= num_buffers, jump to latest completed frame */
    if (ring->completed_frames - ring->delivered_frames >= ring->num_buffers) {
        seq = ring->completed_frames - 1u;
    }
    ring->delivered_frames = seq + 1u;

    if (buf_idx_out)   *buf_idx_out   = (uint32_t)(seq % ring->num_buffers);
    if (frame_seq_out) *frame_seq_out = seq;
    return 0;
}

const void *pcie1433_ring_buffer(const pcie1433_ring_t *ring, uint32_t buf_idx) {
    if (!ring || !ring->img_pool.vaddr || buf_idx >= ring->num_buffers) return NULL;
    return (const uint8_t *)ring->img_pool.vaddr + (size_t)buf_idx * ring->buf_stride;
}

void pcie1433_ring_stop(pcie1433_ring_t *ring) {
    if (!ring || !ring->dev) return;
    if (ring->running) {
        uint32_t ch = ring->dev->dma_base;
        /* Clear per-channel IRQ enable & stop DMA + FPGA */
        uint32_t mode = pcie1433_rd32(ring->dev, ch + CHINCH_DMA_MODE);
        pcie1433_wr32(ring->dev, ch + CHINCH_DMA_MODE, mode & ~0x04000000u);
        pcie1433_wr32(ring->dev, ch + CHINCH_DMA_CMD, 2u);
        (void)pcie1433_rd32(ring->dev, ch + CHINCH_DMA_CMD);
        pcie1433_wr32(ring->dev, FPGA_REG_IRQ_CTRL, 0x200u);
        pcie1433_wr32(ring->dev, FPGA_REG_CMD, 0x40000000u);
        pcie1433_wr32(ring->dev, FPGA_REG_CLK_CTRL, 0);
        ring->running = false;
    }
    pcie1433_dma_free(ring->dev, &ring->img_pool);
    pcie1433_dma_free(ring->dev, &ring->sgl_pool);
    pcie1433_dma_free(ring->dev, &ring->tail_pool);
}
