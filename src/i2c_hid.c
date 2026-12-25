/*
 * i2c_hid.c - simple laptop touchpad support: AMD (Synopsys DesignWare)
 * I2C master + HID-over-I2C client, mouse mode only.
 *
 * Detection (no AML is executed; bytes are scanned like `acpidump -h`):
 *   - Nothing at all happens unless a DSDT/SSDT contains "AMDI0010" or
 *     "AMDI0019" (AMD FCH I2C controller).  QEMU / Hyper-V never match.
 *   - Every Device that carries the HID-over-I2C _DSM UUID or the PNP0C50
 *     id and has an I2cSerialBus resource is a candidate; its 7-bit address,
 *     bus speed, controller name and GpioInt pin (if any) are recorded.
 *   - Controllers are the AMDI0010 devices' Memory32Fixed bases.  If none can
 *     be read from the tables, the fixed AMD FCH I2C bases (0xFEDC2000,
 *     0xFEDC3000, 0xFEDC4000, 0xFEDC5000, 0xFEDC6000, 0xFEDCB000) are used.
 *     A base only counts if DW_IC_COMP_TYPE reads 0x44570140.  If it does
 *     not, the FCH AOAC "power on device" bit is set once and re-checked.
 *
 * The touchpad is left in its power-on "mouse mode" (Windows precision
 * touchpads expose a plain mouse collection until the host switches them
 * to PTP mode), so tap-to-click and the button are done by the touchpad
 * firmware and reports are relative X/Y + buttons.  Reports are polled
 * from the kernel main loop; when the ACPI GpioInt pin is known the AMD
 * GPIO pin level (0xFED81500 + 4*pin, bit 16) gates the read so the bus is
 * only touched when the device has data.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "i2c_hid.h"
#include "acpi.h"
#include "mem.h"
#include "string.h"
#include "serial.h"
#include "stdio.h"
#include "ktime.h"
#include "input.h"

extern rsdt_t *rsdt;
extern xsdt_t *xsdt;
extern fadt_t *fadt;
extern uint64_t pci_map_bar_uc(uint64_t phys, uint64_t size);
/* acpidump.c byte-scan helpers */
extern sdt_t *acpidump_table_at(uint64_t phys);
extern void acpidump_enclosing_device(const uint8_t *aml, uint32_t len, uint32_t off, char *out, int outsz);

#ifndef BUS_I2C
#define BUS_I2C 0x18
#endif

/* ---------------- DesignWare I2C registers ---------------- */
#define DW_CON          0x00
#define DW_TAR          0x04
#define DW_DATA_CMD     0x10
#define DW_SS_HCNT      0x14
#define DW_SS_LCNT      0x18
#define DW_FS_HCNT      0x1C
#define DW_FS_LCNT      0x20
#define DW_INTR_MASK    0x30
#define DW_RAW_INTR     0x34
#define DW_RX_TL        0x38
#define DW_TX_TL        0x3C
#define DW_CLR_INTR     0x40
#define DW_CLR_TX_ABRT  0x54
#define DW_CLR_STOP_DET 0x60
#define DW_ENABLE       0x6C
#define DW_STATUS       0x70
#define DW_TXFLR        0x74
#define DW_RXFLR        0x78
#define DW_SDA_HOLD     0x7C
#define DW_ABRT_SRC     0x80
#define DW_EN_STATUS    0x9C
#define DW_PARAM1       0xF4
#define DW_VERSION      0xF8
#define DW_TYPE         0xFC
#define DW_TYPE_VALUE   0x44570140u
#define DW_INTR_TX_ABRT (1u << 6)
#define DW_INTR_STOP    (1u << 9)
#define DW_CMD_READ     (1u << 8)
#define DW_CMD_STOP     (1u << 9)
#define DW_CMD_RESTART  (1u << 10)

#define AMD_AOAC_BASE   0xFED81E00ull
#define AMD_GPIO_BASE   0xFED81500ull

#define MAX_CTRL 8
#define MAX_CAND 8

typedef struct {
    uint64_t phys;
    volatile uint8_t *mmio;
    char name[8];            /* last ACPI name segment, "" if unknown */
    uint32_t type, version, param1;
    int tx_depth, rx_depth;
    bool ok;
    bool aoac_tried;
    uint16_t cur_tar;
    uint32_t cur_speed;
} dw_ctrl_t;

typedef struct {
    char dev[64];            /* ACPI device path */
    char ctrl[8];            /* controller last segment */
    char hid[12];            /* e.g. ELAN06FA, "" if not seen */
    uint16_t addr;
    uint32_t speed;
    int gpio_pin;            /* -1 = unknown */
    bool gpio_active_low;
} cand_t;

/* Parsed mouse-collection layout */
typedef struct {
    bool found;
    bool touchpad;           /* descriptor also has a Digitizer/Touch Pad app */
    uint8_t report_id;       /* 0 = no report ids */
    uint32_t btn_off, btn_count;
    uint32_t x_off, x_size, y_off, y_size, w_off, w_size;
    bool x_signed, y_signed, w_signed, has_wheel, rel;
} mouse_layout_t;

static struct {
    bool acpi_amd_i2c;
    int nctrl, ncand;
    dw_ctrl_t ctrl[MAX_CTRL];
    cand_t cand[MAX_CAND];
    /* active device */
    bool active;
    dw_ctrl_t *c;
    cand_t *d;
    uint16_t desc_len, bcd, rdesc_len, rdesc_reg, in_reg, max_in, out_reg, max_out, cmd_reg, data_reg;
    uint16_t vid, pid, ver;
    mouse_layout_t ml;
    input_dev_t *idev;
    volatile uint32_t *gpio;
    uint64_t next_poll_us;
    uint32_t reports, motion_reports, errors, empty_reads;
    uint8_t last[64];
    uint32_t last_len;
    bool raw_log;
    char status[96];
} T;

/* ---------------- small helpers ---------------- */
static inline uint32_t rd(dw_ctrl_t *c, uint32_t r) { return *(volatile uint32_t *)(c->mmio + r); }
static inline void wr(dw_ctrl_t *c, uint32_t r, uint32_t v) { *(volatile uint32_t *)(c->mmio + r) = v; }

static bool match(const uint8_t *a, uint32_t len, uint32_t i, const char *s) {
    uint32_t n = 0;
    while (s[n]) n++;
    if (i + n > len) return false;
    for (uint32_t k = 0; k < n; k++) if (a[i + k] != (uint8_t)s[k]) return false;
    return true;
}

static const char *last_seg(const char *path) {
    const char *l = path;
    for (const char *p = path; *p; p++) if (*p == '.' || *p == '\\' || *p == '^') l = p + 1;
    return l;
}

static void copy_seg(char *out, const char *path) {
    const char *s = last_seg(path);
    int i = 0;
    while (s[i] && i < 4) { out[i] = s[i]; i++; }
    out[i] = 0;
}

/* ---------------- ACPI byte scan ---------------- */
#define MAX_TABLES 64
static sdt_t *aml_tabs[MAX_TABLES];
static int aml_n;

static void collect_aml(void) {
    aml_n = 0;
    if (!rsdt && !xsdt) return;
    if (fadt) {
        uint64_t dsdt = fadt->Dsdt;
        if (fadt->header.length >= __builtin_offsetof(fadt_t, X_Dsdt) + sizeof(uint64_t) &&
            fadt->X_Dsdt && fadt->X_Dsdt < 0x0000800000000000ULL) dsdt = fadt->X_Dsdt;
        sdt_t *h = acpidump_table_at(dsdt);
        if (h && h->signature[0] == 'D' && h->signature[1] == 'S') aml_tabs[aml_n++] = h;
    }
    int entries = xsdt ? (int)((xsdt->header.length - sizeof(sdt_t)) / 8)
                       : (int)((rsdt->header.length - sizeof(sdt_t)) / 4);
    for (int i = 0; i < entries && aml_n < MAX_TABLES; i++) {
        uint64_t p = xsdt ? xsdt->tableptrs[i] : rsdt->tableptrs[i];
        sdt_t *h = acpidump_table_at(p);
        if (h && h->signature[0] == 'S' && h->signature[1] == 'S' && h->signature[2] == 'D' && h->signature[3] == 'T')
            aml_tabs[aml_n++] = h;
    }
}

static int find_cand(const char *dev) {
    for (int i = 0; i < T.ncand; i++) if (!strcmp(T.cand[i].dev, dev)) return i;
    return -1;
}

static void add_ctrl(uint64_t phys, const char *name) {
    for (int i = 0; i < T.nctrl; i++) if (T.ctrl[i].phys == phys) {
        if (!T.ctrl[i].name[0] && name) copy_seg(T.ctrl[i].name, name);
        return;
    }
    if (T.nctrl >= MAX_CTRL) return;
    dw_ctrl_t *c = &T.ctrl[T.nctrl++];
    memset(c, 0, sizeof(*c));
    c->phys = phys;
    if (name) copy_seg(c->name, name);
}

static void scan_table(const sdt_t *h) {
    const uint8_t *a = (const uint8_t *)h;
    uint32_t len = h->length;
    char dev[64];
    static const uint8_t hid_dsm[16] = { 0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45,
                                         0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE };
    static const uint8_t eisa_c50[5] = { 0x0C, 0x41, 0xD0, 0x0C, 0x50 };
    for (uint32_t i = sizeof(sdt_t); i + 18 <= len; i++) {
        /* AMD I2C controller ids */
        if (a[i] == 'A' && (match(a, len, i, "AMDI0010") || match(a, len, i, "AMDI0019") ||
                            match(a, len, i, "AMDI0510"))) {
            T.acpi_amd_i2c = true;
            /* Memory32Fixed (86 09 00 rw base len) in the same Device */
            acpidump_enclosing_device(a, len, i, dev, sizeof(dev));
            uint32_t lo = i > 2048 ? i - 2048 : sizeof(sdt_t);
            for (uint32_t j = lo; j + 12 <= len && j < i + 2048; j++) {
                if (a[j] != 0x86 || a[j + 1] != 0x09 || a[j + 2] != 0x00) continue;
                uint32_t base = (uint32_t)a[j + 4] | ((uint32_t)a[j + 5] << 8) |
                                ((uint32_t)a[j + 6] << 16) | ((uint32_t)a[j + 7] << 24);
                uint32_t sz = (uint32_t)a[j + 8] | ((uint32_t)a[j + 9] << 8) |
                              ((uint32_t)a[j + 10] << 16) | ((uint32_t)a[j + 11] << 24);
                if ((base & 0xFFFF0000u) != 0xFEDC0000u || sz < 0x100 || sz > 0x10000) continue;
                char d2[64];
                acpidump_enclosing_device(a, len, j, d2, sizeof(d2));
                if (strcmp(d2, dev)) continue;
                add_ctrl(base, dev);
                break;
            }
            i += 7;
            continue;
        }
        bool is_hid = false;
        if (a[i] == 0xF7 && i + 16 <= len && !memcmp(a + i, hid_dsm, 16)) is_hid = true;
        if (a[i] == 0x0C && i + 5 <= len && !memcmp(a + i, eisa_c50, 5)) is_hid = true;
        if (a[i] == 'P' && match(a, len, i, "PNP0C50")) is_hid = true;
        if (!is_hid) continue;
        acpidump_enclosing_device(a, len, i, dev, sizeof(dev));
        if (dev[0] == '?' || find_cand(dev) >= 0 || T.ncand >= MAX_CAND) continue;
        cand_t *c = &T.cand[T.ncand];
        memset(c, 0, sizeof(*c));
        int k = 0;
        while (dev[k] && k < 63) { c->dev[k] = dev[k]; k++; }
        c->gpio_pin = -1;
        T.ncand++;
    }
}

/* Second pass: resources and _HID strings inside each candidate Device. */
static void scan_resources(const sdt_t *h) {
    const uint8_t *a = (const uint8_t *)h;
    uint32_t len = h->length;
    char dev[64];
    for (uint32_t i = sizeof(sdt_t); i + 23 <= len; i++) {
        if (a[i] == 0x8E && a[i + 5] == 1) {
            uint16_t dlen = (uint16_t)(a[i + 1] | (a[i + 2] << 8));
            uint8_t rev = a[i + 3];
            uint16_t tlen = (uint16_t)(a[i + 10] | (a[i + 11] << 8));
            uint32_t speed = (uint32_t)a[i + 12] | ((uint32_t)a[i + 13] << 8) |
                             ((uint32_t)a[i + 14] << 16) | ((uint32_t)a[i + 15] << 24);
            uint16_t addr = (uint16_t)(a[i + 16] | (a[i + 17] << 8));
            if (rev < 1 || rev > 2 || tlen < 6 || dlen < 15 || dlen > 200 || i + 3 + dlen > len) continue;
            if (speed < 10000 || speed > 5000000 || addr > 0x7F || (a[i + 8] & 1)) continue;
            acpidump_enclosing_device(a, len, i, dev, sizeof(dev));
            int ci = find_cand(dev);
            if (ci < 0 || T.cand[ci].addr) continue;
            T.cand[ci].addr = addr;
            T.cand[ci].speed = speed;
            char src[48];
            uint32_t so = i + 12 + tlen, m = 0;
            while (so + m < i + 3 + dlen && m < 47 && a[so + m] >= 0x20 && a[so + m] <= 0x7E) { src[m] = (char)a[so + m]; m++; }
            src[m] = 0;
            copy_seg(T.cand[ci].ctrl, src);
        } else if (a[i] == 0x8C && a[i + 4] == 0) {
            uint16_t dlen = (uint16_t)(a[i + 1] | (a[i + 2] << 8));
            uint16_t pint = (uint16_t)(a[i + 14] | (a[i + 15] << 8));
            uint16_t srcn = (uint16_t)(a[i + 17] | (a[i + 18] << 8));
            if (a[i + 3] != 1 || dlen < 20 || dlen > 200 || i + 3 + dlen > len) continue;
            if (pint != 23 || srcn < pint + 2 || srcn >= dlen + 3) continue;
            acpidump_enclosing_device(a, len, i, dev, sizeof(dev));
            int ci = find_cand(dev);
            if (ci < 0 || T.cand[ci].gpio_pin >= 0) continue;
            uint16_t iflags = (uint16_t)(a[i + 7] | (a[i + 8] << 8));
            T.cand[ci].gpio_pin = (int)(uint16_t)(a[i + pint] | (a[i + pint + 1] << 8));
            T.cand[ci].gpio_active_low = ((iflags >> 1) & 3) != 0;
        } else if (a[i] == 0x0D && i + 10 <= len) {
            /* String "XXXX####" vendor _HID (ELAN06FA, SYNA..., MSFT0001) */
            bool ok = true;
            for (int k = 1; k <= 8; k++) {
                uint8_t ch = a[i + k];
                if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))) { ok = false; break; }
            }
            if (!ok || a[i + 9] != 0) continue;
            if (match(a, len, i + 1, "PNP0C50") || match(a, len, i + 1, "ACPI0C50")) continue;
            acpidump_enclosing_device(a, len, i, dev, sizeof(dev));
            int ci = find_cand(dev);
            if (ci < 0 || T.cand[ci].hid[0]) continue;
            for (int k = 0; k < 8; k++) T.cand[ci].hid[k] = (char)a[i + 1 + k];
            T.cand[ci].hid[8] = 0;
        }
    }
}

/* ---------------- DW I2C master ---------------- */
static bool dw_check(dw_ctrl_t *c) {
    c->type = rd(c, DW_TYPE);
    c->version = rd(c, DW_VERSION);
    c->param1 = rd(c, DW_PARAM1);
    return c->type == DW_TYPE_VALUE;
}

/* AMD FCH AOAC device numbers for I2C0..I2C3 / I2C4 / I2C5 (coreboot names). */
static int aoac_dev_for(uint64_t phys) {
    switch (phys) {
    case 0xFEDC2000: return 5;
    case 0xFEDC3000: return 6;
    case 0xFEDC4000: return 7;
    case 0xFEDC5000: return 8;
    case 0xFEDC6000: return 9;
    case 0xFEDCB000: return 10;
    default: return -1;
    }
}

static bool dw_disable(dw_ctrl_t *c) {
    wr(c, DW_ENABLE, 0);
    for (int i = 0; i < 500; i++) {
        if (!(rd(c, DW_EN_STATUS) & 1)) return true;
        uint64_t t = ktime_now_us() + 25;
        while (ktime_now_us() < t) __asm__ volatile("pause");
    }
    return false;
}

static void dw_setup(dw_ctrl_t *c, uint16_t tar, uint32_t speed) {
    if (c->cur_tar == tar && c->cur_speed == speed && (rd(c, DW_EN_STATUS) & 1)) return;
    dw_disable(c);
    bool fast = speed >= 400000;
    /* keep firmware SCL timings when set; otherwise assume the ~150 MHz FCH clock */
    if (fast) {
        if (!rd(c, DW_FS_HCNT) || !rd(c, DW_FS_LCNT)) { wr(c, DW_FS_HCNT, 150); wr(c, DW_FS_LCNT, 230); }
    } else {
        if (!rd(c, DW_SS_HCNT) || !rd(c, DW_SS_LCNT)) { wr(c, DW_SS_HCNT, 620); wr(c, DW_SS_LCNT, 720); }
    }
    if (!(rd(c, DW_SDA_HOLD) & 0xFFFF)) wr(c, DW_SDA_HOLD, 30);
    wr(c, DW_CON, 0x01 | ((fast ? 2u : 1u) << 1) | 0x20 | 0x40);
    wr(c, DW_TAR, tar & 0x7F);
    wr(c, DW_INTR_MASK, 0);
    wr(c, DW_RX_TL, 0);
    wr(c, DW_TX_TL, 0);
    (void)rd(c, DW_CLR_INTR);
    wr(c, DW_ENABLE, 1);
    c->cur_tar = tar;
    c->cur_speed = speed;
}

/* Write wlen bytes then (repeated start) read rlen bytes. 0 = ok. */
static int dw_xfer(dw_ctrl_t *c, uint16_t tar, uint32_t speed,
                   const uint8_t *w, uint32_t wlen, uint8_t *r, uint32_t rlen) {
    if (!c->ok || (!wlen && !rlen)) return -1;
    dw_setup(c, tar, speed);
    (void)rd(c, DW_CLR_INTR);
    while (rd(c, DW_RXFLR)) (void)rd(c, DW_DATA_CMD);
    uint64_t deadline = ktime_now_us() + 20000 + (uint64_t)(wlen + rlen) * 60;
    uint32_t wi = 0, rq = 0, rg = 0;
    uint32_t total = wlen + rlen;
    while (wi + rq < total || rg < rlen) {
        uint32_t raw = rd(c, DW_RAW_INTR);
        if (raw & DW_INTR_TX_ABRT) {
            uint32_t src = rd(c, DW_ABRT_SRC);
            (void)rd(c, DW_CLR_TX_ABRT);
            (void)rd(c, DW_CLR_INTR);
            if (T.raw_log) serial_printf("i2c: abort src 0x%x (tar 0x%02x)\n", src, tar);
            return -2;
        }
        /* queue commands while TX FIFO and outstanding reads allow */
        while (wi + rq < total && (int)rd(c, DW_TXFLR) < c->tx_depth) {
            uint32_t cmd;
            bool last = (wi + rq + 1 == total);
            if (wi < wlen) {
                cmd = w[wi++];
            } else {
                if ((int)(rq - rg) >= c->rx_depth - 1) break;
                cmd = DW_CMD_READ;
                if (rq == 0 && wlen) cmd |= DW_CMD_RESTART;
                rq++;
            }
            if (last) cmd |= DW_CMD_STOP;
            wr(c, DW_DATA_CMD, cmd);
        }
        while (rg < rlen && rd(c, DW_RXFLR)) r[rg++] = (uint8_t)rd(c, DW_DATA_CMD);
        if (ktime_now_us() > deadline) { (void)rd(c, DW_CLR_INTR); return -3; }
    }
    /* wait for STOP so the next transfer starts from idle */
    while (!(rd(c, DW_RAW_INTR) & DW_INTR_STOP)) {
        if (rd(c, DW_RAW_INTR) & DW_INTR_TX_ABRT) { (void)rd(c, DW_CLR_TX_ABRT); return -2; }
        if (ktime_now_us() > deadline) return -3;
    }
    (void)rd(c, DW_CLR_STOP_DET);
    return 0;
}

static void probe_ctrl(dw_ctrl_t *c) {
    c->mmio = (volatile uint8_t *)pci_map_bar_uc(c->phys, 0x1000);
    if (!c->mmio) return;
    if (!dw_check(c)) {
        int dev = aoac_dev_for(c->phys);
        if (dev >= 0) {
            volatile uint8_t *aoac = (volatile uint8_t *)pci_map_bar_uc(AMD_AOAC_BASE, 0x1000);
            if (aoac) {
                c->aoac_tried = true;
                aoac[0x40 + dev * 2] |= 0x08;          /* PwrOnDev */
                uint64_t t = ktime_now_us() + 20000;
                while (ktime_now_us() < t && !dw_check(c)) __asm__ volatile("pause");
            }
        }
    }
    if (c->type != DW_TYPE_VALUE) return;
    c->tx_depth = (int)((c->param1 >> 16) & 0xFF) + 1;
    c->rx_depth = (int)((c->param1 >> 8) & 0xFF) + 1;
    if (c->tx_depth < 2 || c->tx_depth > 256) c->tx_depth = 8;
    if (c->rx_depth < 2 || c->rx_depth > 256) c->rx_depth = 8;
    c->ok = true;
}

/* ---------------- HID report descriptor (mouse collection) ---------------- */
static uint32_t ufield(const uint8_t *p, uint32_t n, uint32_t bitoff, uint32_t bits) {
    uint32_t v = 0;
    for (uint32_t b = 0; b < bits && b < 32; b++) {
        uint32_t bit = bitoff + b;
        if (bit / 8 >= n) break;
        if (p[bit / 8] & (1u << (bit % 8))) v |= 1u << b;
    }
    return v;
}
static int32_t sfield(const uint8_t *p, uint32_t n, uint32_t bitoff, uint32_t bits) {
    uint32_t v = ufield(p, n, bitoff, bits);
    if (bits && bits < 32 && (v & (1u << (bits - 1)))) v |= ~0u << bits;
    return (int32_t)v;
}

static void parse_rdesc(const uint8_t *d, uint32_t n, mouse_layout_t *ml) {
    memset(ml, 0, sizeof(*ml));
    uint32_t upage = 0, rsize = 0, rcount = 0, rid = 0;
    int32_t lmin = 0;
    uint32_t usages[16], nus = 0, umin = 0, umax = 0;
    bool have_range = false;
    int depth = 0, mouse_depth = -1;
    uint32_t off[256];
    memset(off, 0, sizeof(off));
    bool ids_used = false;
    for (uint32_t i = 0; i < n;) {
        uint8_t pfx = d[i];
        if (pfx == 0xFE) {                     /* long item */
            if (i + 2 >= n) break;
            i += 3 + d[i + 1];
            continue;
        }
        uint32_t sz = pfx & 3; if (sz == 3) sz = 4;
        if (i + 1 + sz > n) break;
        uint32_t v = 0;
        for (uint32_t k = 0; k < sz; k++) v |= (uint32_t)d[i + 1 + k] << (8 * k);
        int32_t sv = (int32_t)v;
        if (sz == 1) sv = (int8_t)v; else if (sz == 2) sv = (int16_t)v;
        uint8_t tag = pfx & 0xFC;
        i += 1 + sz;
        switch (tag) {
        case 0x04: upage = v; break;                         /* Usage Page */
        case 0x14: lmin = sv; break;                         /* Logical Min */
        case 0x74: rsize = v; break;                         /* Report Size */
        case 0x94: rcount = v; break;                        /* Report Count */
        case 0x84: rid = v & 0xFF; ids_used = true; break;   /* Report ID */
        case 0x08:                                           /* Usage */
            if (nus < 16) usages[nus++] = (sz == 4) ? v : ((upage << 16) | v);
            break;
        case 0x18: umin = (sz == 4) ? v : ((upage << 16) | v); have_range = true; break;
        case 0x28: umax = (sz == 4) ? v : ((upage << 16) | v); have_range = true; break;
        case 0xA0: {                                         /* Collection */
            uint32_t u = nus ? usages[0] : 0;
            if (v == 1) {                                    /* Application */
                if (u == 0x00010002 && !ml->found && mouse_depth < 0) mouse_depth = depth;
                if (u == 0x000D0005) ml->touchpad = true;
            }
            depth++;
            nus = 0; have_range = false;
            break;
        }
        case 0xC0:                                           /* End Collection */
            depth--;
            if (mouse_depth >= 0 && depth == mouse_depth) {
                mouse_depth = -1;
                if (ml->x_size && ml->y_size) ml->found = true;
            }
            nus = 0; have_range = false;
            break;
        case 0x80: {                                         /* Input */
            uint32_t base = off[rid];
            bool in_mouse = mouse_depth >= 0 && !ml->found;
            if (in_mouse && !(v & 1)) {
                if ((ml->x_size == 0 && ml->btn_count == 0) || ml->report_id == rid) {
                    ml->report_id = (uint8_t)rid;
                    for (uint32_t f = 0; f < rcount; f++) {
                        uint32_t u;
                        if (f < nus) u = usages[f];
                        else if (have_range) u = umin + f;
                        else u = nus ? usages[nus - 1] : 0;
                        if (have_range && umax && u > umax) u = umax;
                        uint32_t bo = base + f * rsize;
                        if ((u >> 16) == 0x09) {
                            if (ml->btn_count == 0) ml->btn_off = bo;
                            if (ml->btn_count < 3) ml->btn_count++;
                        } else if (u == 0x00010030 && !ml->x_size) {
                            ml->x_off = bo; ml->x_size = rsize; ml->x_signed = lmin < 0; ml->rel = (v & 4) != 0;
                        } else if (u == 0x00010031 && !ml->y_size) {
                            ml->y_off = bo; ml->y_size = rsize; ml->y_signed = lmin < 0;
                        } else if (u == 0x00010038 && !ml->w_size) {
                            ml->w_off = bo; ml->w_size = rsize; ml->w_signed = lmin < 0; ml->has_wheel = true;
                        }
                    }
                }
            }
            off[rid] = base + rsize * rcount;
            nus = 0; have_range = false;
            break;
        }
        case 0x90: case 0xB0:                                /* Output / Feature */
            nus = 0; have_range = false;
            break;
        default: break;
        }
    }
    if (!ids_used) ml->report_id = 0;
    if (ml->x_size > 32) ml->x_size = 32;
    if (ml->y_size > 32) ml->y_size = 32;
    if (ml->w_size > 32) ml->w_size = 32;
}

/* ---------------- HID-over-I2C ---------------- */
static int hid_reg_read(uint16_t reg, uint8_t *buf, uint32_t n) {
    uint8_t w[2] = { (uint8_t)reg, (uint8_t)(reg >> 8) };
    return dw_xfer(T.c, T.d->addr, T.d->speed, w, 2, buf, n);
}

static int hid_cmd(uint8_t opcode, uint8_t low) {
    uint8_t w[4] = { (uint8_t)T.cmd_reg, (uint8_t)(T.cmd_reg >> 8), low, opcode };
    return dw_xfer(T.c, T.d->addr, T.d->speed, w, 4, NULL, 0);
}

static bool try_device(dw_ctrl_t *c, cand_t *d) {
    uint8_t hd[30];
    T.c = c; T.d = d;
    /* HID descriptor register is 0x0001 for almost every I2C-HID part (the
     * _DSM returns it; ELAN/Synaptics/MSFT all use 1, some use 0x20). */
    static const uint16_t regs[] = { 0x0001, 0x0020 };
    int ri;
    for (ri = 0; ri < 2; ri++) {
        memset(hd, 0, sizeof(hd));
        if (hid_reg_read(regs[ri], hd, 30) == 0 && hd[0] == 30 && hd[1] == 0 && hd[2] == 0 && hd[3] == 1) break;
    }
    if (ri == 2) return false;
    T.desc_len = 30;
    T.bcd = (uint16_t)(hd[2] | hd[3] << 8);
    T.rdesc_len = (uint16_t)(hd[4] | hd[5] << 8);
    T.rdesc_reg = (uint16_t)(hd[6] | hd[7] << 8);
    T.in_reg = (uint16_t)(hd[8] | hd[9] << 8);
    T.max_in = (uint16_t)(hd[10] | hd[11] << 8);
    T.out_reg = (uint16_t)(hd[12] | hd[13] << 8);
    T.max_out = (uint16_t)(hd[14] | hd[15] << 8);
    T.cmd_reg = (uint16_t)(hd[16] | hd[17] << 8);
    T.data_reg = (uint16_t)(hd[18] | hd[19] << 8);
    T.vid = (uint16_t)(hd[20] | hd[21] << 8);
    T.pid = (uint16_t)(hd[22] | hd[23] << 8);
    T.ver = (uint16_t)(hd[24] | hd[25] << 8);
    serial_printf("i2c-hid: %s (%s) at %s 0x%02x: HID desc vid %04x pid %04x ver %04x, report desc %u bytes, max input %u\n",
                  d->dev, d->hid[0] ? d->hid : "?", c->name[0] ? c->name : "I2C", d->addr,
                  T.vid, T.pid, T.ver, T.rdesc_len, T.max_in);
    if (T.rdesc_len < 10 || T.rdesc_len > 4096 || T.max_in < 3) return false;

    hid_cmd(0x08, 0x00);                       /* SET_POWER ON */
    ktime_busywait_ms(2);
    hid_cmd(0x01, 0x00);                       /* RESET */
    ktime_busywait_ms(100);
    uint8_t junk[64];
    uint32_t ml = T.max_in > sizeof(junk) ? sizeof(junk) : T.max_in;
    dw_xfer(c, d->addr, d->speed, NULL, 0, junk, ml);   /* reset sentinel 00 00 */

    uint8_t *rd_buf = (uint8_t *)kalloc(T.rdesc_len);
    if (!rd_buf) return false;
    int rc = hid_reg_read(T.rdesc_reg, rd_buf, T.rdesc_len);
    if (rc) {
        serial_printf("i2c-hid: report descriptor read failed (%d)\n", rc);
        kfree(rd_buf);
        return false;
    }
    parse_rdesc(rd_buf, T.rdesc_len, &T.ml);
    kfree(rd_buf);
    serial_printf("i2c-hid: mouse collection %s%s: id %u buttons %u@%u X %u@%u Y %u@%u wheel %u@%u %s\n",
                  T.ml.found ? "found" : "NOT found", T.ml.touchpad ? " (touchpad)" : "",
                  T.ml.report_id, T.ml.btn_count, T.ml.btn_off, T.ml.x_size, T.ml.x_off,
                  T.ml.y_size, T.ml.y_off, T.ml.w_size, T.ml.w_off, T.ml.rel ? "relative" : "absolute");
    return T.ml.found && T.ml.rel;
}

static void register_input(void) {
    char name[64];
    snprintf(name, sizeof(name), "%s:00 %04X:%04X Touchpad", T.d->hid[0] ? T.d->hid : "I2C-HID", T.vid, T.pid);
    input_dev_t *d = input_allocate(name, BUS_I2C, T.vid, T.pid);
    if (!d) return;
    input_set_capability(d, EV_KEY, BTN_LEFT);
    input_set_capability(d, EV_KEY, BTN_RIGHT);
    input_set_capability(d, EV_KEY, BTN_MIDDLE);
    input_set_capability(d, EV_REL, REL_X);
    input_set_capability(d, EV_REL, REL_Y);
    if (T.ml.has_wheel) input_set_capability(d, EV_REL, REL_WHEEL);
    if (input_register(d) == 0) T.idev = d;
}

void i2c_hid_init(void) {
    memset(&T, 0, sizeof(T));
    snprintf(T.status, sizeof(T.status), "no AMD I2C controller in ACPI");
    collect_aml();
    for (int t = 0; t < aml_n; t++) scan_table(aml_tabs[t]);
    if (!T.acpi_amd_i2c) {
        serial_printf("i2c-hid: no AMDI0010 I2C controller in ACPI, touchpad driver idle\n");
        return;
    }
    for (int t = 0; t < aml_n; t++) scan_resources(aml_tabs[t]);
    if (T.nctrl == 0) {
        static const uint64_t fch[] = { 0xFEDC2000, 0xFEDC3000, 0xFEDC4000, 0xFEDC5000, 0xFEDC6000, 0xFEDCB000 };
        for (unsigned i = 0; i < sizeof(fch) / sizeof(fch[0]); i++) add_ctrl(fch[i], NULL);
    }
    for (int i = 0; i < T.nctrl; i++) {
        dw_ctrl_t *c = &T.ctrl[i];
        probe_ctrl(c);
        serial_printf("i2c: controller %s at 0x%llx: comp_type 0x%08x ver 0x%08x fifo tx %d rx %d%s %s\n",
                      c->name[0] ? c->name : "-", (unsigned long long)c->phys, c->type, c->version,
                      c->tx_depth, c->rx_depth, c->aoac_tried ? " (AOAC power-on)" : "", c->ok ? "ok" : "absent");
    }
    for (int i = 0; i < T.ncand; i++) {
        cand_t *d = &T.cand[i];
        if (!d->speed) d->speed = 400000;
        serial_printf("i2c-hid: ACPI device %s hid %s addr 0x%02x speed %u controller %s gpio %d%s\n",
                      d->dev, d->hid[0] ? d->hid : "?", d->addr, d->speed, d->ctrl[0] ? d->ctrl : "?",
                      d->gpio_pin, d->gpio_active_low ? " active-low" : "");
    }
    /* Pass 1: candidates on their named controller; touchpad-looking ones first.
     * Pass 2: any controller.  A descriptor with a Touch Pad collection wins. */
    int best_c = -1, best_d = -1;
    for (int pass = 0; pass < 2 && best_d < 0; pass++) {
        for (int di = 0; di < T.ncand; di++) {
            cand_t *d = &T.cand[di];
            if (!d->addr) continue;
            for (int ci = 0; ci < T.nctrl; ci++) {
                dw_ctrl_t *c = &T.ctrl[ci];
                if (!c->ok) continue;
                bool named = d->ctrl[0] && c->name[0] && !strcmp(d->ctrl, c->name);
                if (pass == 0 && !named) continue;
                if (pass == 1 && named) continue;
                if (!try_device(c, d)) continue;
                if (best_d < 0 || T.ml.touchpad) { best_c = ci; best_d = di; }
                if (T.ml.touchpad) goto chosen;
            }
        }
    }
chosen:
    if (best_d < 0) {
        snprintf(T.status, sizeof(T.status), "no working I2C-HID mouse/touchpad (%d controllers, %d ACPI devices)",
                 T.nctrl, T.ncand);
        serial_printf("i2c-hid: %s\n", T.status);
        return;
    }
    if (T.c != &T.ctrl[best_c] || T.d != &T.cand[best_d] || !T.ml.found) {
        if (!try_device(&T.ctrl[best_c], &T.cand[best_d])) { snprintf(T.status, sizeof(T.status), "re-probe failed"); return; }
    }
    if (T.d->gpio_pin >= 0 && T.d->gpio_pin < 256 && T.d->gpio_active_low) {
        volatile uint8_t *g = (volatile uint8_t *)pci_map_bar_uc(AMD_GPIO_BASE & ~0xFFFull, 0x1000);
        if (g) T.gpio = (volatile uint32_t *)(g + (AMD_GPIO_BASE & 0xFFF) + 4u * (uint32_t)T.d->gpio_pin);
    }
    register_input();
    T.active = T.idev != NULL;
    snprintf(T.status, sizeof(T.status), "%s %04x:%04x on %s 0x%02x, %s",
             T.d->hid[0] ? T.d->hid : "I2C-HID", T.vid, T.pid, T.c->name[0] ? T.c->name : "I2C",
             T.d->addr, T.gpio ? "GPIO-gated polling" : "timed polling");
    serial_printf("i2c-hid: touchpad ready: %s\n", T.status);
}

bool i2c_hid_active(void) { return T.active; }

static void handle_report(const uint8_t *buf, uint32_t n) {
    if (n < 2) return;
    uint32_t len = (uint32_t)(buf[0] | buf[1] << 8);
    if (len <= 2 || len > n) { T.empty_reads++; return; }
    const uint8_t *p = buf + 2;
    uint32_t pn = len - 2;
    if (T.ml.report_id) {
        if (p[0] != T.ml.report_id) return;
        p++; pn--;
    }
    T.reports++;
    T.last_len = len > sizeof(T.last) ? sizeof(T.last) : len;
    memcpy(T.last, buf, T.last_len);
    if (T.raw_log) {
        serial_printf("i2c-hid: report");
        for (uint32_t i = 0; i < len && i < 16; i++) serial_printf(" %02x", buf[i]);
        serial_printf("\n");
    }
    uint32_t b = ufield(p, pn, T.ml.btn_off, T.ml.btn_count);
    int32_t dx = T.ml.x_signed ? sfield(p, pn, T.ml.x_off, T.ml.x_size) : (int32_t)ufield(p, pn, T.ml.x_off, T.ml.x_size);
    int32_t dy = T.ml.y_signed ? sfield(p, pn, T.ml.y_off, T.ml.y_size) : (int32_t)ufield(p, pn, T.ml.y_off, T.ml.y_size);
    int32_t w = 0;
    if (T.ml.has_wheel)
        w = T.ml.w_signed ? sfield(p, pn, T.ml.w_off, T.ml.w_size) : (int32_t)ufield(p, pn, T.ml.w_off, T.ml.w_size);
    if (dx || dy) T.motion_reports++;
    input_dev_t *d = T.idev;
    input_event(d, EV_KEY, BTN_LEFT, (b & 1) != 0);
    input_event(d, EV_KEY, BTN_RIGHT, (b & 2) != 0);
    input_event(d, EV_KEY, BTN_MIDDLE, (b & 4) != 0);
    if (dx) input_event(d, EV_REL, REL_X, dx);
    if (dy) input_event(d, EV_REL, REL_Y, dy);
    if (w) input_event(d, EV_REL, REL_WHEEL, w);
    input_sync(d);
}

void i2c_hid_poll(void) {
    if (!T.active) return;
    uint64_t now = ktime_now_us();
    if (T.gpio) {
        if (*T.gpio & (1u << 16)) return;      /* active-low line idle */
        if (now < T.next_poll_us) return;
        T.next_poll_us = now + 1000;
    } else {
        if (now < T.next_poll_us) return;
        T.next_poll_us = now + 8000;
    }
    uint8_t buf[128];
    uint32_t n = T.max_in > sizeof(buf) ? sizeof(buf) : T.max_in;
    int rc = dw_xfer(T.c, T.d->addr, T.d->speed, NULL, 0, buf, n);
    if (rc) { T.errors++; T.next_poll_us = now + 20000; return; }
    if (!T.gpio) {
        /* No interrupt line: a device that repeats its last report would
         * replay motion, so ignore an exact repeat of the previous report. */
        uint32_t len = (uint32_t)(buf[0] | buf[1] << 8);
        if (len > 2 && len <= n && len == T.last_len && !memcmp(buf, T.last, len)) return;
    }
    handle_report(buf, n);
}

void i2c_hid_command(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "raw")) {
        T.raw_log = !T.raw_log;
        printf("touchpad: raw report logging to serial %s\n", T.raw_log ? "on" : "off");
        return;
    }
    if (argc > 1 && !strcmp(argv[1], "rescan")) {
        if (T.idev) { printf("touchpad: already registered, reboot to rescan\n"); return; }
        i2c_hid_init();
    } else if (argc > 1) {
        printf("usage: touchpad [raw|rescan]\n");
        return;
    }
    printf("touchpad: %s\n", T.status);
    printf("  ACPI AMD I2C: %s, %d controller(s), %d I2C-HID device(s)\n",
           T.acpi_amd_i2c ? "yes" : "no", T.nctrl, T.ncand);
    for (int i = 0; i < T.nctrl; i++) {
        dw_ctrl_t *c = &T.ctrl[i];
        printf("  ctrl %s 0x%llx type 0x%08x ver 0x%08x %s%s\n", c->name[0] ? c->name : "-",
               (unsigned long long)c->phys, c->type, c->version, c->ok ? "ok" : "absent",
               c->aoac_tried ? " (AOAC)" : "");
    }
    for (int i = 0; i < T.ncand; i++) {
        cand_t *d = &T.cand[i];
        printf("  dev %s hid %s addr 0x%02x %u Hz on %s gpio %d%s\n", d->dev, d->hid[0] ? d->hid : "?",
               d->addr, d->speed, d->ctrl[0] ? d->ctrl : "?", d->gpio_pin, d->gpio_active_low ? " low" : "");
    }
    if (T.active) {
        printf("  vid %04x pid %04x, report desc %u, max input %u, mouse report id %u, %u buttons, X %u bits, Y %u bits%s\n",
               T.vid, T.pid, T.rdesc_len, T.max_in, T.ml.report_id, T.ml.btn_count, T.ml.x_size, T.ml.y_size,
               T.ml.has_wheel ? ", wheel" : "");
        printf("  reports %u (motion %u), empty %u, errors %u, gpio %s\n", T.reports, T.motion_reports,
               T.empty_reads, T.errors, T.gpio ? ((*T.gpio & (1u << 16)) ? "high" : "LOW") : "-");
        if (T.last_len) {
            printf("  last:");
            for (uint32_t i = 0; i < T.last_len && i < 16; i++) printf(" %02x", T.last[i]);
            printf("\n");
        }
    }
}
