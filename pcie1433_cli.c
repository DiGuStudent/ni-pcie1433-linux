/* SPDX-License-Identifier: MIT
 *
 * NI PCIe-1433 Linux VFIO Driver CLI Utility
 * Supports probe, PoCL control, pixel clock detection, Camera Link UART
 * (ASCII / hex / passive listen), single-frame grab, continuous ring streaming
 * (Area-Scan & Line-Scan), hardware ROI, and built-in 2D Ramp pixel verification.
 */

#define _GNU_SOURCE
#include "pcie1433.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool file_exists(const char *path) {
    if (!path || !*path) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static const char *resolve_bitstream(const char *explicit_path) {
    if (explicit_path && *explicit_path) return explicit_path;
    const char *env = getenv("PCIE1433_BITSTREAM");
    if (env && file_exists(env)) return env;
    static const char *candidates[] = {
        "./Class07.dat",
        "./firmware/Class07.dat",
        "/usr/local/share/pcie1433/Class07.dat",
        "/usr/share/pcie1433/Class07.dat",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (file_exists(candidates[i])) return candidates[i];
    }
    return NULL;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "NI PCIe-1433 Linux VFIO Driver & Acquisition CLI (MIT)\n"
        "Usage:\n"
        "  %s probe  [--bdf <BDF>] [--dat <Class07.dat>] [--force]\n"
        "  %s pocl   <on|off|status> [--bdf <BDF>] [--dat <Class07.dat>]\n"
        "  %s clock  [--bdf <BDF>] [--dat <Class07.dat>]\n"
        "  %s uart   <baud> [<ascii_tx> | --hex <HEX> | --listen] [--read-ms <ms>] [--bdf <BDF>] [--dat <Class07.dat>]\n"
        "  %s grab   --mode <base|med|full|80bit> --width <W> --height <H>\n"
        "            [--bpp <8|10|12|14|16>] [--taps <N>] [--roi <L,T,W,H>]\n"
        "            [--linescan <0|1>] [--dval <0|1>] [--test <0..6>] [--verify-ramp]\n"
        "            [--timeout <ms>] [--out <file.pgm|file.raw>] [--bdf <BDF>] [--dat <Class07.dat>]\n"
        "  %s stream --mode <base|med|full|80bit> --width <W> --height <H>\n"
        "            [--bpp <8|10|12|14|16>] [--taps <N>] [--roi <L,T,W,H>]\n"
        "            [--linescan <0|1>] [--dval <0|1>] [--test <0..6>] [--verify-ramp]\n"
        "            [--frames <N>] [--buffers <B>] [--timeout <ms>] [--out <last.pgm|last.raw>]\n"
        "            [--bdf <BDF>] [--dat <Class07.dat>]\n"
        "\n"
        "Environment:\n"
        "  PCIE1433_BITSTREAM  Default path to Class07.dat (otherwise searches ./Class07.dat,\n"
        "                      /usr/local/share/pcie1433/Class07.dat, /usr/share/pcie1433/Class07.dat)\n",
        prog, prog, prog, prog, prog, prog);
}

static int parse_hex_string(const char *hex, uint8_t *out, size_t max_len) {
    size_t n = 0;
    int hi = -1;
    for (const char *p = hex; *p; p++) {
        if (isspace((unsigned char)*p) || *p == ':' || *p == '-') continue;
        int v = -1;
        if (*p >= '0' && *p <= '9') v = *p - '0';
        else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
        else return -1;
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= max_len) return -1;
            out[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    return (hi < 0) ? (int)n : -1;
}

static int save_pgm(const char *path, const uint8_t *buf, const pcie1433_acq_cfg_t *cfg) {
    uint32_t w = cfg->roi_width  ? cfg->roi_width  : cfg->width;
    uint32_t h = cfg->roi_height ? cfg->roi_height : cfg->height;
    size_t row_bytes = pcie1433_calc_row_bytes(cfg);

    FILE *f = fopen(path, "wb");
    if (!f) { perror("fopen"); return -1; }

    if (cfg->bit_depth <= 8) {
        fprintf(f, "P5\n%u %u\n255\n", w, h);
        for (uint32_t y = 0; y < h; y++) {
            fwrite(buf + (size_t)y * row_bytes, 1, w, f);
        }
    } else {
        uint32_t maxv = (cfg->bit_depth < 16) ? ((1u << cfg->bit_depth) - 1u) : 65535u;
        fprintf(f, "P5\n%u %u\n%u\n", w, h, maxv);
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *p16 = (const uint16_t *)(buf + (size_t)y * row_bytes);
            for (uint32_t x = 0; x < w; x++) {
                uint16_t v = p16[x];
                uint8_t be[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xFF) };
                fwrite(be, 1, 2, f);
            }
        }
    }
    fclose(f);
    return 0;
}

static size_t verify_2d_ramp(const uint8_t *buf, const pcie1433_acq_cfg_t *cfg) {
    uint32_t w = cfg->roi_width  ? cfg->roi_width  : cfg->width;
    uint32_t h = cfg->roi_height ? cfg->roi_height : cfg->height;
    size_t row_bytes = pcie1433_calc_row_bytes(cfg);
    uint32_t mask = (cfg->bit_depth >= 16) ? 0xFFFFu : ((1u << cfg->bit_depth) - 1u);
    uint32_t eff_taps = cfg->num_taps ? cfg->num_taps : 1u;
    uint32_t x_clks = (cfg->width + eff_taps - 1u) / eff_taps;
    uint32_t y_lines = cfg->height;

    size_t mismatches = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = buf + (size_t)y * row_bytes;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t gx = x + cfg->roi_left;
            uint32_t gy = y + cfg->roi_top;
            uint16_t exp = (uint16_t)(((x_clks - (gx / eff_taps)) + (y_lines - gy)) & mask);
            uint16_t act = (cfg->bit_depth <= 8) ? row[x] : ((const uint16_t *)row)[x];
            if (act != exp) {
                if (mismatches < 8) {
                    fprintf(stderr, "  ramp mismatch at (%u,%u): got=0x%x expected=0x%x\n",
                            x, y, act, exp);
                }
                mismatches++;
            }
        }
    }
    return mismatches;
}

static void parse_acq_args(int argc, char **argv, int start_idx,
                           pcie1433_acq_cfg_t *cfg, const char **dat_out,
                           const char **out_path_out, uint32_t *frames_out,
                           uint32_t *buffers_out, int *timeout_out, bool *verify_ramp_out) {
    pcie1433_cl_mode_t mode = CL_MODE_BASE;
    uint32_t w = 640, h = 480, bpp = 8, taps = 0;
    uint32_t roi_l = 0, roi_t = 0, roi_w = 0, roi_h = 0;
    int test_pat = 0;
    bool linescan = false;
    uint32_t dval = 1;

    for (int i = start_idx; i < argc; i++) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "base") == 0)       mode = CL_MODE_BASE;
            else if (strcmp(m, "med") == 0)   mode = CL_MODE_MED;
            else if (strcmp(m, "full") == 0)  mode = CL_MODE_FULL;
            else if (strcmp(m, "80bit") == 0) mode = CL_MODE_80BIT;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc)    w = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc)     h = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bpp") == 0 && i + 1 < argc)        bpp = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--taps") == 0 && i + 1 < argc)       taps = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--linescan") == 0 && i + 1 < argc)   linescan = atoi(argv[++i]) != 0;
        else if (strcmp(argv[i], "--dval") == 0 && i + 1 < argc)       dval = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--test") == 0 && i + 1 < argc)       test_pat = atoi(argv[++i]);
        else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc && timeout_out) *timeout_out = atoi(argv[++i]);
        else if (strcmp(argv[i], "--verify-ramp") == 0 && verify_ramp_out) *verify_ramp_out = true;
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc && out_path_out) *out_path_out = argv[++i];
        else if (strcmp(argv[i], "--dat") == 0 && i + 1 < argc && dat_out) *dat_out = argv[++i];
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc && frames_out) *frames_out = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--buffers") == 0 && i + 1 < argc && buffers_out) *buffers_out = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--roi") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%u,%u,%u,%u", &roi_l, &roi_t, &roi_w, &roi_h);
        }
    }
    if (taps == 0) {
        if (mode == CL_MODE_BASE)       taps = 2;
        else if (mode == CL_MODE_MED)   taps = 4;
        else if (mode == CL_MODE_FULL)  taps = 8;
        else                            taps = (bpp == 8) ? 10 : 8;
    }

    pcie1433_cfg_preset(cfg, mode, w, h, bpp, taps);
    cfg->linescan   = linescan;
    cfg->dval_mode  = dval;
    cfg->test_image = (pcie1433_test_image_t)test_pat;
    if (roi_w > 0 && roi_h > 0) {
        cfg->roi_left   = roi_l;
        cfg->roi_top    = roi_t;
        cfg->roi_width  = roi_w;
        cfg->roi_height = roi_h;
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(argv[0]);
        return (argc < 2) ? 1 : 0;
    }

    const char *cmd = argv[1];
    const char *bdf = NULL;
    const char *dat_arg = NULL;
    for (int i = 2; i < argc; i++) {
        if ((strcmp(argv[i], "--dat") == 0 || strcmp(argv[i], "--load") == 0) && i + 1 < argc) {
            dat_arg = argv[++i];
        } else if (strcmp(argv[i], "--bdf") == 0 && i + 1 < argc) {
            bdf = argv[++i];
        }
    }

    const char *dat = resolve_bitstream(dat_arg);
    if (!dat) {
        fprintf(stderr,
                "[pcie1433] FPGA bitstream Class07.dat not found.\n"
                "           Pass --dat /path/to/Class07.dat or export PCIE1433_BITSTREAM=/path/to/Class07.dat\n");
        return 2;
    }

    pcie1433_dev_t dev;
    if (pcie1433_open(&dev, bdf) < 0) return 2;

    printf("[pcie1433] Opened %s (IOMMU group %d, BAR0=%zu B, IRQ=%s)\n",
           dev.bdf, dev.iommu_group, dev.bar0_size,
           dev.irq_type == 1 ? "MSI" : (dev.irq_type == 0 ? "INTx" : "poll"));
    printf("  CHInCh: sig=0x%08x rev=%u cap=0x%08x dma_base=0x%x num_ch=%u stride=0x%x max_sgl=%u loader=0x%x\n",
           pcie1433_rd32(&dev, CHINCH_REG_SIGNATURE),
           dev.chinch_rev, dev.chinch_cap, dev.dma_base,
           dev.num_dma_ch, dev.dma_stride, dev.max_sgl_block, dev.loader_off);

    int rc = 0;

    if (strcmp(cmd, "probe") == 0) {
        bool force = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--force") == 0) force = true;
        }
        rc = pcie1433_load_fpga_dat(&dev, dat, force);
        if (rc == 0) {
            int temp_mc = 0;
            bool clk_locked = false;
            pcie1433_read_temp_mc(&dev, &temp_mc);
            pcie1433_detect_pixel_clock(&dev, 300, &clk_locked);
            uint32_t feat = pcie1433_rd32(&dev, FPGA_REG_FEATURES);
            uint32_t pocl = pcie1433_get_pocl_status(&dev);
            struct rlimit rl;
            getrlimit(RLIMIT_MEMLOCK, &rl);
            printf("  Bitstream  : %s\n", dat);
            printf("  FPGA Sig   : 0x%08x\n", pcie1433_rd32(&dev, FPGA_REG_BITSTREAM_SIG));
            printf("  FPGA Temp  : %.2f C (raw=0x%08x)\n", temp_mc / 1000.0, pcie1433_rd32(&dev, FPGA_REG_SYSMON_TEMP));
            printf("  Features   : 0x%08x (PoCL capable=%d)\n", feat, (feat >> 28) & 1);
            printf("  PoCL Stat  : 0x%08x\n", pocl);
            printf("  Pixel Clk  : %s\n", clk_locked ? "LOCKED" : "NOT DETECTED");
            if (rl.rlim_cur == RLIM_INFINITY) {
                printf("  Memlock    : unlimited\n");
            } else {
                printf("  Memlock    : %.1f MiB (soft)\n", (double)rl.rlim_cur / (1024.0 * 1024.0));
            }
        }
    } else if (strcmp(cmd, "pocl") == 0 && argc >= 3) {
        rc = pcie1433_load_fpga_dat(&dev, dat, false);
        if (rc == 0) {
            if (strcmp(argv[2], "on") == 0)       rc = pcie1433_set_pocl(&dev, true);
            else if (strcmp(argv[2], "off") == 0) rc = pcie1433_set_pocl(&dev, false);
            printf("  PoCL ctrl=0x%08x status=0x%08x\n",
                   pcie1433_rd32(&dev, FPGA_REG_POCL_CTRL), pcie1433_get_pocl_status(&dev));
        }
    } else if (strcmp(cmd, "clock") == 0) {
        rc = pcie1433_load_fpga_dat(&dev, dat, false);
        if (rc == 0) {
            bool locked = false;
            rc = pcie1433_detect_pixel_clock(&dev, 500, &locked);
            printf("  Camera Pixel Clock Locked: %s\n", locked ? "YES" : "NO");
        }
    } else if (strcmp(cmd, "uart") == 0 && argc >= 3) {
        uint32_t baud = (uint32_t)strtoul(argv[2], NULL, 0);
        const char *hex_tx = NULL;
        const char *ascii_tx = NULL;
        bool listen_only = false;
        int read_ms = 500;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--hex") == 0 && i + 1 < argc)          hex_tx = argv[++i];
            else if (strcmp(argv[i], "--listen") == 0)                  listen_only = true;
            else if (strcmp(argv[i], "--read-ms") == 0 && i + 1 < argc) read_ms = atoi(argv[++i]);
            else if (strcmp(argv[i], "--dat") == 0 || strcmp(argv[i], "--bdf") == 0) { i++; }
            else if (!ascii_tx && argv[i][0] != '-')                    ascii_tx = argv[i];
        }
        rc = pcie1433_load_fpga_dat(&dev, dat, false);
        if (rc == 0) {
            rc = pcie1433_uart_init(&dev, baud);
            if (rc == 0) {
                if (hex_tx) {
                    uint8_t txbuf[512];
                    int txlen = parse_hex_string(hex_tx, txbuf, sizeof(txbuf));
                    if (txlen < 0) {
                        fprintf(stderr, "[pcie1433] Invalid --hex string: %s\n", hex_tx);
                        rc = -1;
                    } else {
                        int n = pcie1433_uart_write(&dev, txbuf, (size_t)txlen, 500);
                        printf("  TX (%d bytes @ %u baud, hex): %s\n", n, baud, hex_tx);
                    }
                } else if (ascii_tx && !listen_only) {
                    int n = pcie1433_uart_write(&dev, (const uint8_t *)ascii_tx, strlen(ascii_tx), 500);
                    printf("  TX (%d bytes @ %u baud, ascii): %s\n", n, baud, ascii_tx);
                }
                if (rc == 0) {
                    uint8_t rx[1024] = {0};
                    int r = pcie1433_uart_read(&dev, rx, sizeof(rx) - 1, read_ms);
                    printf("  RX (%d bytes):", r);
                    for (int i = 0; i < r; i++) printf(" %02x", rx[i]);
                    printf("\n");
                    if (r > 0) {
                        printf("  RX ASCII: ");
                        for (int i = 0; i < r; i++) putchar((rx[i] >= 32 && rx[i] < 127) ? rx[i] : '.');
                        printf("\n");
                    }
                }
            }
        }
    } else if (strcmp(cmd, "grab") == 0) {
        pcie1433_acq_cfg_t cfg;
        const char *out_path = NULL;
        int timeout_ms = 3000;
        bool verify_ramp = false;
        parse_acq_args(argc, argv, 2, &cfg, &dat, &out_path, NULL, NULL, &timeout_ms, &verify_ramp);

        rc = pcie1433_load_fpga_dat(&dev, dat, false);
        if (rc == 0) {
            size_t frame_bytes = pcie1433_calc_frame_bytes(&cfg);
            uint8_t *buf = malloc(frame_bytes);
            if (!buf) { rc = -1; }
            else {
                printf("[pcie1433] Grabbing %ux%u (ROI %u,%u %ux%u) %u-bit %u-tap (mode=%d, linescan=%d, dval=%u, test=%d, %zu B)...\n",
                       cfg.width, cfg.height, cfg.roi_left, cfg.roi_top, cfg.roi_width, cfg.roi_height,
                       cfg.bit_depth, cfg.num_taps, (int)cfg.cl_mode, (int)cfg.linescan,
                       cfg.dval_mode, (int)cfg.test_image, frame_bytes);
                rc = pcie1433_grab_single_frame(&dev, &cfg, buf, frame_bytes, timeout_ms);
                if (rc == 0) {
                    printf("[pcie1433] SUCCESS! First 16 bytes:");
                    for (int i = 0; i < 16 && i < (int)frame_bytes; i++) printf(" %02x", buf[i]);
                    printf("\n");
                    if (verify_ramp && cfg.test_image == CL_TEST_2D_RAMP) {
                        size_t bad = verify_2d_ramp(buf, &cfg);
                        size_t total_px = (size_t)(cfg.roi_width ? cfg.roi_width : cfg.width) *
                                          (size_t)(cfg.roi_height ? cfg.roi_height : cfg.height);
                        printf("[pcie1433] 2D Ramp verify: %zu mismatches / %zu pixels -> %s\n",
                               bad, total_px, bad == 0 ? "PASS" : "FAIL");
                        if (bad > 0) rc = 2;
                    }
                    if (out_path) {
                        if (strstr(out_path, ".pgm")) {
                            save_pgm(out_path, buf, &cfg);
                        } else {
                            FILE *f = fopen(out_path, "wb");
                            if (f) { fwrite(buf, 1, frame_bytes, f); fclose(f); }
                        }
                        printf("[pcie1433] Saved frame to %s\n", out_path);
                    }
                }
                free(buf);
            }
        }
    } else if (strcmp(cmd, "stream") == 0) {
        pcie1433_acq_cfg_t cfg;
        const char *out_path = NULL;
        uint32_t num_frames = 100, num_buffers = 4;
        int timeout_ms = 3000;
        bool verify_ramp = false;
        parse_acq_args(argc, argv, 2, &cfg, &dat, &out_path, &num_frames, &num_buffers, &timeout_ms, &verify_ramp);

        rc = pcie1433_load_fpga_dat(&dev, dat, false);
        if (rc == 0) {
            pcie1433_ring_t ring;
            printf("[pcie1433] Streaming %u frames @ %ux%u %u-bit %u-tap (mode=%d, linescan=%d, dval=%u, test=%d, ring=%u, %zu B/frame)...\n",
                   num_frames, cfg.roi_width, cfg.roi_height, cfg.bit_depth, cfg.num_taps,
                   (int)cfg.cl_mode, (int)cfg.linescan, cfg.dval_mode, (int)cfg.test_image,
                   num_buffers, pcie1433_calc_frame_bytes(&cfg));
            rc = pcie1433_ring_start(&dev, &ring, &cfg, num_buffers);
            if (rc == 0) {
                double t0 = now_sec();
                uint32_t last_idx = 0;
                uint64_t last_seq = 0, got = 0, first_seq = 0;
                for (uint32_t i = 0; i < num_frames; i++) {
                    uint32_t bidx = 0;
                    uint64_t seq = 0;
                    rc = pcie1433_ring_wait_frame(&ring, timeout_ms, &bidx, &seq);
                    if (rc < 0) {
                        fprintf(stderr, "[pcie1433] Stream timeout at frame %u/%u (completed=%llu)\n",
                                i, num_frames, (unsigned long long)ring.completed_frames);
                        break;
                    }
                    if (i == 0) { t0 = now_sec(); first_seq = seq; }
                    last_idx = bidx;
                    last_seq = seq;
                    got++;
                }
                double dt = now_sec() - t0;
                uint64_t hw_frames = (last_seq >= first_seq) ? (last_seq - first_seq + 1u) : got;
                double fps = (dt > 0.0 && hw_frames > 1) ? ((double)(hw_frames - 1u) / dt) : 0.0;
                double mbps = fps * (double)ring.frame_bytes / (1024.0 * 1024.0);
                double line_rate = fps * (double)(cfg.roi_height ? cfg.roi_height : cfg.height);
                int temp_mc = 0;
                pcie1433_read_temp_mc(&dev, &temp_mc);
                printf("[pcie1433] STREAM DONE: received=%llu hw_frames=%llu in %.3f s -> %.1f FPS (%.1f MiB/s, %.0f lines/s), FPGA=%.1f C\n",
                       (unsigned long long)got, (unsigned long long)hw_frames, dt, fps, mbps, line_rate, temp_mc / 1000.0);
                if (rc == 0) {
                    const uint8_t *last_ptr = (const uint8_t *)pcie1433_ring_buffer(&ring, last_idx);
                    if (verify_ramp && cfg.test_image == CL_TEST_2D_RAMP && last_ptr) {
                        size_t bad = verify_2d_ramp(last_ptr, &cfg);
                        size_t total_px = (size_t)(cfg.roi_width ? cfg.roi_width : cfg.width) *
                                          (size_t)(cfg.roi_height ? cfg.roi_height : cfg.height);
                        printf("[pcie1433] 2D Ramp verify (frame #%llu): %zu mismatches / %zu pixels -> %s\n",
                               (unsigned long long)last_seq, bad, total_px, bad == 0 ? "PASS" : "FAIL");
                        if (bad > 0) rc = 2;
                    }
                    if (out_path && last_ptr) {
                        if (strstr(out_path, ".pgm")) {
                            save_pgm(out_path, last_ptr, &cfg);
                        } else {
                            FILE *f = fopen(out_path, "wb");
                            if (f) { fwrite(last_ptr, 1, ring.frame_bytes, f); fclose(f); }
                        }
                        printf("[pcie1433] Saved last frame (seq=%llu, buf=%u) to %s\n",
                               (unsigned long long)last_seq, last_idx, out_path);
                    }
                }
                pcie1433_ring_stop(&ring);
            }
        }
    } else {
        usage(argv[0]);
        rc = 1;
    }

    pcie1433_close(&dev);
    return rc == 0 ? 0 : 1;
}
