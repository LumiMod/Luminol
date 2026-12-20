/*
 * Panasonic LUMIX DC-S5 (pvc03v) board emulation
 *
 * Minimal machine model for bringing up the official firmware boot chain:
 *   4x Cortex-A7, 512 MiB DDR at 0x80000000, on-chip SRAM at 0x70000000,
 *   GIC-400 at 0x70001000, SP804 timers, PL011 UARTs, NAND controller stub,
 *   and RAM-backed stubs for the system-control windows.
 *
 * The machine intentionally does not use arm_load_kernel(): the firmware
 * images are raw binaries linked at absolute addresses (loader1 at 0,
 * loader3 at 0x80000000, program at 0x86280000).  -kernel loads the image
 * at 0x80000000 and starts every CPU there; additional images (program.bin)
 * can be placed with -device loader,file=...,addr=0x86280000.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/boards.h"
#include "hw/char/serial.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "hw/arm/boot.h"
#include "target/arm/cpu.h"
#include "hw/intc/arm_gic.h"
#include "hw/ssi/pl022.h"
#include "hw/ssi/ssi.h"
#include "qemu/log.h"
#include "hw/loader.h"
#include "hw/misc/unimp.h"
#include "hw/irq.h"
#include "exec/address-spaces.h"
#include "sysemu/reset.h"
#include "sysemu/sysemu.h"
#include "qemu/notify.h"
#include "qemu/timer.h"
#include "net/net.h"
#include "ui/console.h"
#include "ui/input.h"
#include <math.h>

#define PVC03V_NUM_CPUS        4
#define PVC03V_RAM_BASE        0x80000000ULL
#define PVC03V_RAM_SIZE        (2 * GiB)
#define PVC03V_LOW_RAM_BASE    0x00000000ULL
#define PVC03V_LOW_RAM_SIZE    (1 * MiB)
#define PVC03V_SRAM_BASE       0x70000000ULL
#define PVC03V_SRAM_SIZE       (4 * MiB)  /* bring-up: RTOS message ring at 0x70100Axx */
#define PVC03V_SYSCTL_BASE     0x7C000000ULL
#define PVC03V_SYSCTL_SIZE     (4 * MiB)  /* bring-up: per-mode context save banks at 0x7C3C/0x7C3E */
#define PVC03V_PERIPH_BASE     0x7F000000ULL
#define PVC03V_PERIPH_SIZE     (2 * MiB)

#define PVC03V_GIC_DIST        0x70001000ULL
#define PVC03V_GIC_CPUIF       0x70002000ULL
#define PVC03V_GIC_CPU_STRIDE  0x8000ULL
#define PVC03V_UART_BASE       0x7F050000ULL
#define PVC03V_UART_STRIDE     0x1000ULL
#define PVC03V_SP804_BASE      0x7F020000ULL
#define PVC03V_SP804_STRIDE    0x1000ULL
#define PVC03V_SP804_COUNT     13
#define PVC03V_SP804_CHANNELS  (PVC03V_SP804_COUNT * 2)
/* Firmware-private serial channels (loader3 table at low RAM 0x97f8). */
#define PVC03V_FWUART_BASE     0x7F040000ULL
#define PVC03V_FWUART_STRIDE   0x1000ULL
#define PVC03V_FWUART_COUNT    7
/* Free-running microsecond counter used by the loader3 delay engine.
 * loader3 reads [0x6ff8] as a pointer and then [ptr + 4] as the counter,
 * so the table is programmed with (counter_base - 4). */
#define PVC03V_TICK_BASE       0x7F02F000ULL
/* Backing store for the NAND part.  The boot chain addresses it
 * through the controller at 0x70021000; mapped above the 32-bit ARM
 * address space at 0x100000000 so it never collides with DDR Bank 0/1
 * aliases (0x00000000..0x6FFFFFFF).
 * The captured baseline starts at page 0 and spans 65536 pages (132 MiB);
 * the emulated part continues to the full 8192-eraseblock geometry below. */
#define PVC03V_NAND_FLASH_BASE 0x100000000ULL
#define PVC03V_NAND_PAGE_SIZE  2112
/* Physical backing is 1 GiB (8192 eraseblocks), matching the geometry the
 * updater's data-partition erase walks (blocks 0..8191).  The captured
 * baseline only covers the first 132 MiB; normal runs keep nand_flash_len at
 * the loaded length so the rest reads as erased flash.  PVC03V_NAND_EXTEND=1
 * exposes the full backing for update experiments. */
#define PVC03V_NAND_FLASH_SIZE (524288ULL * PVC03V_NAND_PAGE_SIZE)
/* Boot window switch (loader1 writes 0x102, loader2 writes 0x104). */
#define PVC03V_BOOTWIN_BASE    0x7C148000ULL
/* Audio DMA channel 1 register window (inside the 0x7C000000 sysctl RAM).
 * Opt-in capture overlays this range so the PCM source/length written by the
 * firmware's AVIO layer can be copied out without changing guest state. */
#define PVC03V_AUDIO_BASE      0x7C140600ULL
#define PVC03V_AUDIO_SIZE      0x300
#define PVC03V_AUDIO_MAX_BYTES (16 * MiB)
/* loader2's DDR handshake register. */
#define PVC03V_DDR_HANDSHAKE   0x7C015210ULL
/* DDR PHY register block touched by the loader2 body. */
#define PVC03V_DDR_PHY_BASE    0x7C3C0000ULL
#define PVC03V_DDR_PHY_SIZE    0x10000
/* On-chip CEVA-XM4 DMEM (256 KiB @ 0x7B100000) + PMEM (64 KiB @ 0x7B140000)
 * SRAM, borrowed by loader2 at cold boot before DDR init — NOT a Bank-0 DDR
 * alias! 0x7B190000..0x7B19FFFF (64 KiB) is the Sony IMX410 sensor/SLVS-EC
 * serial bus hub (0x7B193400..4B). */
#define PVC03V_XM4_SRAM_BASE   0x7B100000ULL
#define PVC03V_XM4_SRAM_SIZE   (320 * KiB)
#define PVC03V_IMX410_BASE     0x7B190000ULL
#define PVC03V_IMX410_SIZE     (64 * KiB)
/* Media/DSP microcode window: the stage-job builder copies blobs from
 * program data to 0x7B000000..0x7B030000.  This 1 MiB is the gap just
 * below the loader2 DDR alias; without it the first copy store takes a
 * synchronous external abort (DFAR 0x7B020000) and the RTOS dies in its
 * abort dispatcher. */
#define PVC03V_MEDIA_RAM_BASE  0x7B000000ULL
#define PVC03V_MEDIA_RAM_SIZE  (1 * MiB)
/* SP804 is private to hw/timer/arm_timer.c (no public header). */
#define TYPE_SP804 "sp804"

/* GIC SPI numbers (INTID = 32 + SPI).  From the official DTB. */
/* The RTOS enables IRQ 36 while programming SP804 timer 0 as its
 * periodic system tick (CTRL=0xF2, LOAD=0x6978), so the real SP804
 * IRQ base is 36, not 24.  (24 is never enabled by the guest.) */
#define PVC03V_IRQ_SP804       36
#define PVC03V_IRQ_UART0       53
#define PVC03V_IRQ_UART1       54
#define PVC03V_IRQ_UART2       262
#define PVC03V_IRQ_UART3       263
#define PVC03V_IRQ_UART4       264
#define PVC03V_IRQ_KEY         100
#define PVC03V_I2C_BASE        0x7F058000ULL
#define PVC03V_I2C_STRIDE      0x100ULL
#define PVC03V_I2C_COUNT       5
#define PVC03V_IRQ_I2C         282

/* Enough lines for UART4 (264) plus the internal 32. */
#define PVC03V_GIC_NUM_IRQ     544

/* OSD scanout: two 1024x768 BGRA planes in DDR (stride 4096).  The
 * firmware/service payloads write pixels directly; the machine model
 * scans plane A into the QEMU console. */
#define PVC03V_OSD_A_BASE      0x8DC00000ULL
#define PVC03V_OSD_WIDTH       1024
#define PVC03V_OSD_HEIGHT      768
#define PVC03V_OSD_STRIDE      4096
#define PVC03V_OSD_RAM_OFFSET  (PVC03V_OSD_A_BASE - PVC03V_RAM_BASE)

/* Virtual key controller used by the QEMU keyboard and test payloads.
 * Register layout (32-bit):
 *   +0x00 pressed bitmap      (RO)
 *   +0x04 press-event latch   (W1C)
 *   +0x08 IRQ enable mask     (RW)
 *   +0x0c IRQ status / ack    (RO / W1C)
 * The bitmap uses the firmware's keyevent codes (LEFT=2, RIGHT=0x10,
 * UP=8, DOWN=1, CENTER=0x20, Q_MENU=0x4000, ...). */
#define PVC03V_KEY_BASE        0x7F03F000ULL
/* Debug-only virtual control panel.  Guest firmware never touches this
 * window; host scripts and the service bridge can use it to move the
 * drive/mode dials, change battery voltage, or assert the power lever.
 * Registers are little-endian 32-bit (halfword-writable via 0x9C too). */
#define PVC03V_CTL_BASE        0x7F03E000ULL
#define PVC03V_CTL_SIZE        0x1000
#define PVC03V_CTL_DRIVE       0x00 /* ADC block 0 ch 1 (Left Drive Mode Dial) */
#define PVC03V_CTL_MODE        0x04 /* ADC block 1 ch 4 (Right Mode Dial) */
#define PVC03V_CTL_BATTERY     0x08 /* ADC block 0 ch 11 (main battery) */
#define PVC03V_CTL_AUX         0x0c /* ADC block 2 ch 3 (aux battery/temp) */
#define PVC03V_CTL_FLAGS       0x10
#define PVC03V_CTL_FLAG_POWER_OFF  (1u << 1)
#define PVC03V_SVC_BUF_SIZE    2048
#define PVC03V_DEMO_BASE       0x88000000ULL

/* Bring-up: per-channel control-register shim (see pvc03v_chan_ctl_write). */
typedef struct PVC03VChanCtl {
    void *s;
    int ch;
} PVC03VChanCtl;

/*
 * Bring-up: SoC timer-IRQ pulse shaper.
 *
 * The RTOS system-tick ISR (program VA 0x6485178, called for INTID 36)
 * counts ten interrupts and then runs the scheduler tick, but it never
 * writes the SP804 TimerXIntClr register.  The SP804's INTR output is
 * therefore a level that stays high, while QEMU's GIC only latches a new
 * interrupt when the input level changes (gic_set_irq returns early when
 * the level is unchanged).  The observed result is exactly one tick and
 * a parked 2-tick sleep.  The real SoC integrates these PrimeCell timers
 * behind a pulse shaper, so each timer event produces a fresh GIC edge.
 * Model that shaper here: forward the raise, then drop the line again a
 * microsecond later so the next timer period is a new edge.  This does
 * not touch the SP804's own RIS/MIS state, which the guest can still
 * read faithfully.
 */
typedef struct PVC03VTimerPulse {
    qemu_irq out;
    QEMUTimer *lower;
} PVC03VTimerPulse;

/*
 * Faithful GIC-400 CPU-interface window proxy.  This SoC decodes one
 * independent GICC window per core (the firmware writes fixed bases such
 * as 0x7001A000 for core 3, and the park routine 0x64A8580 selects the
 * base from the current core), but QEMU's CPU-interface MemoryRegion is
 * banked by current_cpu.  Aliasing the single banked region would route a
 * cross-core write into the caller's bank (observed: a core-3 CTLR=0
 * write from cpu0 disabled cpu0's interface instead).  These proxies
 * borrow the matching vCPU identity for the duration of the access.
 */
typedef struct PVC03VGicCpuWin {
    void *s;
    int cpu;
} PVC03VGicCpuWin;

typedef struct PVC03VAdcCtx {
    void *s;
    int block;
} PVC03VAdcCtx;

typedef struct PVC03VBtnGpioCtx {
    void *s;
    hwaddr addr;
    uint32_t key_mask;
    bool active_high;
    bool last_pressed;   /* bring-up: edge logging for PVC03V_KEY_TRACE */
} PVC03VBtnGpioCtx;

/*
 * Five observed I2C controller windows at 0x7F058000 + index * 0x100.
 *
 * The original ISR family at 0x064f... tests status bit 3 and signals its
 * error event; changing only status bit 0 does not enter that path.  The
 * model therefore exposes an explicit generic-controller-error profile:
 * a START write sets error bit 3 and controller pending bit 4, and the
 * original worker handles the retry/cleanup.  This is not an ACK, a peer
 * reply, or a NACK claim; the physical cause is not identified.
 * PVC03V_I2C_NO_ERROR=1 leaves transactions without modeled completion.
 */
typedef struct PVC03VI2cCtx {
    void *s;
    int index;
    qemu_irq irq;
    uint32_t regs[5];
    uint64_t reads;
    uint64_t writes;
    uint64_t starts;
    uint64_t errors;
    uint64_t irq_assertions;
    uint64_t irq_clears;
    bool irq_level;
} PVC03VI2cCtx;

/*
 * SSP peers used by the real PL022 model (PVC03V_SSP_PL022=1).
 *
 * Channel 3 carries the three-byte RTC/backup-register protocol reconstructed
 * from the V2.9 firmware: two big-endian command bytes (register address plus
 * a read bit in bit 0), then one data byte.  The first two response bytes are
 * 0xff.  Cold-reset register contents are an explicit experimental assumption,
 * not an identified physical chip.  The other channels stay on an open bus
 * (MISO low), matching the previous zero-ACK behaviour.
 */
#define TYPE_PVC03V_RTC_PEER "pvc03v-rtc-peer"
OBJECT_DECLARE_SIMPLE_TYPE(PVC03VRtcPeer, PVC03V_RTC_PEER)

struct PVC03VRtcPeer {
    SSIPeripheral parent_obj;
    uint8_t registers[0x8000];
    bool defined[0x8000];
    uint16_t command;
    unsigned position;
    uint64_t reads;
    uint64_t writes;
    uint64_t unknown_reads;
    uint64_t malformed_frames;
};

static void pvc03v_rtc_reset(DeviceState *dev)
{
    PVC03VRtcPeer *s = PVC03V_RTC_PEER(dev);
    unsigned reg;

    memset(s->registers, 0, sizeof(s->registers));
    memset(s->defined, 0, sizeof(s->defined));
    for (reg = 0x0402; reg <= 0x0410; reg += 2) {
        s->defined[reg >> 1] = true;
    }
    for (reg = 0x0420; reg <= 0x043e; reg += 2) {
        s->defined[reg >> 1] = true;
    }
    s->defined[0x0440 >> 1] = true;
    s->registers[0x040e >> 1] = 1;
    s->command = 0;
    s->position = 0;
    s->reads = 0;
    s->writes = 0;
    s->unknown_reads = 0;
    s->malformed_frames = 0;
    SSI_PERIPHERAL(s)->cs = false;
}

static int pvc03v_rtc_set_cs(SSIPeripheral *dev, bool selected)
{
    PVC03VRtcPeer *s = PVC03V_RTC_PEER(dev);

    if (!selected && s->position && s->position != 3) {
        s->malformed_frames++;
    }
    s->command = 0;
    s->position = 0;
    return 0;
}

static uint32_t pvc03v_rtc_transfer(SSIPeripheral *dev, uint32_t value)
{
    PVC03VRtcPeer *s = PVC03V_RTC_PEER(dev);
    unsigned reg, index;
    uint8_t result = 0xff;

    switch (s->position++) {
    case 0:
        s->command = (value & 0xff) << 8;
        return 0xff;
    case 1:
        s->command |= value & 0xff;
        return 0xff;
    case 2:
        reg = s->command & ~1;
        index = reg >> 1;
        if (s->command & 1) {
            s->reads++;
            if (!s->defined[index]) {
                s->unknown_reads++;
            }
            result = s->registers[index];
        } else {
            s->writes++;
            s->registers[index] = value & 0xff;
            s->defined[index] = true;
        }
        if (getenv("PVC03V_RTC_TRACE")) {
            fprintf(stderr,
                    "pvc03v.rtc: %s reg=0x%04x tx=0x%02x rx=0x%02x\n",
                    (s->command & 1) ? "read" : "write", reg,
                    (unsigned)(value & 0xff), result);
        }
        return result;
    default:
        s->malformed_frames++;
        return 0xff;
    }
}

static void pvc03v_rtc_realize(SSIPeripheral *dev, Error **errp)
{
    pvc03v_rtc_reset(DEVICE(dev));
}

static void pvc03v_rtc_class_init(ObjectClass *klass, void *data)
{
    SSIPeripheralClass *sc = SSI_PERIPHERAL_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    sc->realize = pvc03v_rtc_realize;
    sc->transfer = pvc03v_rtc_transfer;
    sc->set_cs = pvc03v_rtc_set_cs;
    sc->cs_polarity = SSI_CS_HIGH;
    dc->reset = pvc03v_rtc_reset;
    dc->desc = "PVC03V experimental three-byte RTC/backup peer";
}

static const TypeInfo pvc03v_rtc_type = {
    .name = TYPE_PVC03V_RTC_PEER,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(PVC03VRtcPeer),
    .class_init = pvc03v_rtc_class_init,
};

static void pvc03v_ssp_register_types(void)
{
    type_register_static(&pvc03v_rtc_type);
}

type_init(pvc03v_ssp_register_types)

#define PVC03V_BTN_GPIO_COUNT 10

typedef struct PVC03VState {
    MachineState parent_obj;

    ARMCPU cpus[PVC03V_NUM_CPUS];
    int num_cpus;
    DeviceState *gic;
    DeviceState *timer[PVC03V_SP804_CHANNELS];
    MemoryRegion sp804_win[PVC03V_SP804_CHANNELS];
    MemoryRegion low_ram;
    MemoryRegion low_alias;
    MemoryRegion bank1_low_alias;
    MemoryRegion sram;
    MemoryRegion sram_window;
    /* Bring-up: entry stub for the resource-partition SRAM helper. */
    MemoryRegion sram_helper;
    MemoryRegion sysctl;
    MemoryRegion audio_cap;
    uint32_t audio_src;
    uint32_t audio_len;
    int audio_captures;
    const char *audio_path;
    bool audio_trace;
    MemoryRegion stage_status;
    /* DMP SMAPH-H OpenVG/2D GPU at 0x7C168000 (IRQs 256/257/258). */
    MemoryRegion dmp_gpu;
    uint32_t dmp_regs[0x3000 / 4];
    uint32_t dmp_c1_regs[0x100];
    uint32_t dmp_c2_regs[0x200];
    uint32_t dmp_grad_lut[256];
    uint32_t dmp_grad_idx;
    uint32_t dmp_fb_pa;
    uint32_t dmp_fb_w;
    uint32_t dmp_fb_h;
    bool dmp_fb_active;
    bool dmp_surface_resized;
    bool liveview_pattern;
    uint8_t *ram_ptr;
    QEMUTimer *dmp_timer;
    qemu_irq dmp_irq_render;
    qemu_irq dmp_irq_surf;
    qemu_irq dmp_irq_blt;
    uint32_t dmp_pending;
    uint32_t dmp_job_count;
    bool dmp_trace;
    /* Hardware ADC blocks (0x7F030000/1000/2000) & active-low GPIO pads. */
    MemoryRegion adc_mr[3];
    PVC03VAdcCtx adc_ctx[3];
    MemoryRegion i2c_mr[PVC03V_I2C_COUNT];
    PVC03VI2cCtx i2c_ctx[PVC03V_I2C_COUNT];
    MemoryRegion btn_gpio_mr[PVC03V_BTN_GPIO_COUNT];
    PVC03VBtnGpioCtx btn_gpio_ctx[PVC03V_BTN_GPIO_COUNT];
    /* AVIO display timing generator VD pulses (GIC INTIDs 196, 230, 231, 232,
     * 233) and sensor/IPU vertical drive pulses (GIC INTIDs 192, 193). */
    QEMUTimer *vd_irq_timer;
    QEMUTimer *vd_irq_lower_timer;
    qemu_irq vd_start_irq;
    qemu_irq vd_irq_0;
    qemu_irq vd_irq_0_end;
    qemu_irq vd_irq_1;
    qemu_irq vd_irq_1_end;
    qemu_irq sensor_vd0_irq;
    qemu_irq sensor_vd1_irq;
    uint32_t vd_phase;
    /* Bring-up: five firmware serial/DMA channel control windows. */
    MemoryRegion chan_ctl[5];
    uint32_t chan_ctl_regs[5][4];
    PVC03VChanCtl chan_ctl_ctx[5];
    /* Faithful per-core GICC windows (see PVC03VGicCpuWin). */
    MemoryRegion gic_cpu_win[PVC03V_NUM_CPUS];
    PVC03VGicCpuWin gic_cpu_win_ctx[PVC03V_NUM_CPUS];
    MemoryRegion sysctl_ddr;
    MemoryRegion bootwin;
    MemoryRegion xm4_sram;
    MemoryRegion imx410_bus;
    MemoryRegion media_ram;
    MemoryRegion periph;
    MemoryRegion nand;
    MemoryRegion nand_flash;
    /* Length of the NAND image actually loaded into nand_flash (bytes).
     * Reads beyond this return erased-flash 0xFF semantics, matching real
     * NAND behaviour for pages never captured in our dump. */
    uint64_t nand_flash_len;
    /* NAND program/erase model.  Writes are opt-in (PVC03V_FLASH_ALLOW_WRITE)
     * and, when PVC03V_FLASH_SAVE is set, the modified image is written on a
     * clean QEMU exit only.  The input flash image is never written in place. */
    bool nand_writable;
    bool nand_wr_active;
    bool nand_status_fail;
    uint32_t nand_wr_pos;
    uint8_t nand_wr_buf[PVC03V_NAND_PAGE_SIZE];
    const char *nand_save_path;
    bool nand_saved;
    Notifier nand_save_notifier;
    uint8_t nand_regs[0x1000];
    uint16_t nand_id;       /* bring-up: fabricated chip ID (see write) */
    uint32_t nand_addr;
    uint32_t nand_page;
    uint32_t nand_block;
    uint32_t nand_pos;
    /* NAND read pipeline: loader1 issues commands for several 512-byte
     * blocks before draining the data port, so the controller behaves
     * like a command FIFO whose entries are consumed in issue order. */
    uint32_t nand_fifo[64];
    uint32_t nand_adv_pushed;
    uint32_t nand_spare_off;      /* RTOS copy DMA: user-spare window base */
    uint8_t nand_spare_left;      /* and how many bytes remain in it */
    bool nand_spare_mask_b7;      /* mask BCH tail byte on quarters 1..3 */
    MemoryRegion nand_dma_ipc;    /* IPC channel 0 @ 0x7F000D00 for NAND DMA */
    uint32_t nand_dma_ipc_regs[4];
    MemoryRegion pwr_gpio;        /* Power-lever GPIO @ 0x7F081000 */
    uint32_t pwr_gpio_reg;
    MemoryRegion media_dsp_hs;    /* Media DSP #0 handshake @ 0x7B004000 */
    MemoryRegion media_dsp1_hs;   /* Media DSP #1 handshake @ 0x7B044200 */
    uint32_t nand_fifo_head;
    uint32_t nand_fifo_tail;
    uint32_t nand_fifo_count;
    uint32_t nand_blk_off;
    uint32_t nand_blk_pos;
    bool nand_blk_active;
    bool nand_meta_active;
    uint32_t nand_meta_pos;
    uint32_t bootwin_code;
    uint32_t ddr_handshake;
    MemoryRegion ddr_phy;
    uint32_t ddr_phy_regs[PVC03V_DDR_PHY_SIZE / 4];
    MemoryRegion tick;
    MemoryRegion fwuart;
    DeviceState *pl022[PVC03V_FWUART_COUNT];
    DeviceState *rtc_peer;
    MemoryRegion spi_cs_bridge;
    uint32_t spi_cs_value;
    uint32_t fwuart_regs[PVC03V_FWUART_COUNT][0x20];
    uint8_t fwuart_rx[PVC03V_FWUART_COUNT][64];
    uint8_t fwuart_rx_head[PVC03V_FWUART_COUNT];
    uint8_t fwuart_rx_tail[PVC03V_FWUART_COUNT];
    /* Minimal system-controller model at 0x7F038000.  The firmware
     * writes 0xffffffff across +0x000..0x0ec (clock/PLL defaults) and
     * then polls +0x32c bit 9 as "PLL ready" with a 90-unit timeout
     * (driver at program VA 0x6499042).  Linux pvc_init_early reads
     * +0x78 (=0xf) and +0x7c (=3) as version/config fields. */
    MemoryRegion syscon;
    uint32_t syscon_regs[0x1000 / 4];
    MemoryRegion key;
    qemu_irq key_irq;
    /* Optional out-of-band service char backend (PVC03V_SVC). */
    CharBackend svc_chr;
    uint8_t svc_buf[PVC03V_SVC_BUF_SIZE];
    size_t svc_len;
    bool svc_trace;
    uint32_t key_state;
    uint32_t key_latch;
    uint32_t key_irq_enable;
    bool key_trace;      /* bring-up: PVC03V_KEY_TRACE input logging */
    /* Virtual control panel: dials, battery, aux, power lever. */
    MemoryRegion ctl;
    uint32_t ctl_drive_dial;
    uint32_t ctl_mode_dial;
    uint32_t ctl_battery;
    uint32_t ctl_aux;
    uint32_t ctl_flags;
    QemuInputHandlerState *key_handler;
    QemuConsole *osd_con;
    QEMUTimer *osd_timer;
    /* Bring-up: periodic SGI-0 to all cores (see the timer setup in
     * pvc03v_machine_init). */
    QEMUTimer *sched_timer;
    /* Bring-up: completes the missing resource-service request. */
    QEMUTimer *res_timer;
    /* Bring-up: periodic SGI-14 tick source (see pvc03v_tick_sgi14). */
    QEMUTimer *tick_sgi_timer;
    /* Bring-up: LCD VD event-state shim (see pvc03v_lcd_vd_shim). */
    QEMUTimer *lcd_vd_timer;
    uint32_t lcd_vd_phase;
    /* Bring-up experiment: official factory OSD self-test (see
     * pvc03v_osd_selftest). */
    QEMUTimer *osd_selftest_timer;
    uint32_t osd_selftest_phase;
    /* Bring-up: SP804 timer-IRQ pulse shapers (see PVC03VTimerPulse). */
    PVC03VTimerPulse sp804_pulse[PVC03V_SP804_CHANNELS];
    uint8_t *osd_ptr;
    bool kernel_loaded;
    bool boot_loader1;
    bool demo_mode;
    /* Bring-up experiment: media-init calls elided at runtime. */
    bool media_patch_done;
    bool res_patch_done;
    bool park_patch_done;
    bool console_patch_done;
    bool svc_wait_patch_done;
} PVC03VState;

#define TYPE_PVC03V_MACHINE "pvc03v-machine"
OBJECT_DECLARE_SIMPLE_TYPE(PVC03VState, PVC03V_MACHINE)

static bool pvc03v_nand_trace_enabled(void);

/*
 * Debug helper for the GIC CPU-interface trace: return the guest PC of
 * the vCPU performing the current MMIO access.  arm_gic.c cannot call
 * cpu_get_pc() (not linked into libcommon) nor include target/arm/cpu.h,
 * so it calls back into the machine model, which has the ARM CPU state.
 * Only used by the env-gated PVC03V_GICC_TRACE diagnostics.
 */
unsigned long pvc03v_gicc_writer_pc(void);

unsigned long pvc03v_gicc_writer_pc(void)
{
    CPUState *cs = current_cpu;

    if (!cs) {
        return 0;
    }
    return (unsigned long)ARM_CPU(cs)->env.regs[15];
}

static MemTxResult pvc03v_gic_cpu_win_read(void *opaque, hwaddr offset,
                                           uint64_t *data, unsigned size,
                                           MemTxAttrs attrs)
{
    PVC03VGicCpuWin *w = opaque;
    CPUState *saved = current_cpu;
    MemTxResult r;

    current_cpu = qemu_get_cpu(w->cpu);
    r = address_space_read(&address_space_memory,
                           PVC03V_GIC_CPUIF + offset, attrs, data, size);
    current_cpu = saved;
    return r;
}

static MemTxResult pvc03v_gic_cpu_win_write(void *opaque, hwaddr offset,
                                            uint64_t value, unsigned size,
                                            MemTxAttrs attrs)
{
    PVC03VGicCpuWin *w = opaque;
    CPUState *saved = current_cpu;
    MemTxResult r;

    current_cpu = qemu_get_cpu(w->cpu);
    r = address_space_write(&address_space_memory,
                            PVC03V_GIC_CPUIF + offset, attrs, &value, size);
    current_cpu = saved;
    return r;
}

static const MemoryRegionOps pvc03v_gic_cpu_win_ops = {
    .read_with_attrs = pvc03v_gic_cpu_win_read,
    .write_with_attrs = pvc03v_gic_cpu_win_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

static void pvc03v_sp804_pulse_lower(void *opaque)
{
    PVC03VTimerPulse *p = opaque;

    qemu_irq_lower(p->out);
}

static void pvc03v_sp804_pulse(void *opaque, int n, int level)
{
    PVC03VTimerPulse *p = opaque;

    if (level) {
        qemu_irq_raise(p->out);
        timer_mod(p->lower,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000);
    } else {
        timer_del(p->lower);
        qemu_irq_lower(p->out);
    }
}

static uint64_t pvc03v_tick_read(void *opaque, hwaddr offset, unsigned size)
{
    /* 1 MHz free-running counter: the loaders compare two samples. */
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000;
}

static void pvc03v_tick_write(void *opaque, hwaddr offset,
                              uint64_t value, unsigned size)
{
    /* 1 MHz free-running counter: the loaders compare two samples.
     * Bring-up trace: see whether the RTOS programs this block as its
     * periodic tick source (IRQ 36 is the only timer-ish SPI it
     * enables, and the 13th SP804 is never programmed). */
    if (pvc03v_nand_trace_enabled()) {
        fprintf(stderr, "pvc03v.tick: write off=%#x val=%#x size=%u\n",
                (unsigned)offset, (unsigned)value, size);
    }
}

static const MemoryRegionOps pvc03v_tick_ops = {
    .read = pvc03v_tick_read,
    .write = pvc03v_tick_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Bring-up shim: SRAM helper entry stub (PVC03V_SRAM_HELPER_STUB,
 * default enabled, =0 to disable).
 *
 * After the five staged resource files complete, the RTOS loads a
 * 0x1800-byte helper routine from the resource partition (sector
 * 0x100 onward) into a RAM buffer at 0x8c98940, copies it to
 * SRAM+0x28000 and calls it (blx 0x70028001).  This emulator's
 * resource partition beyond the five staged files is synthetic, so
 * the loader's lookup returns 0xffff, the helper buffer is filled
 * with 0xff, and executing it as Thumb raises an undefined-instruction
 * exception that ends in the firmware's fatal fault logger (which
 * itself faults in its literal pool and spins on cpu0).  Until the
 * real resource dump is available, replace the helper entry with a
 * minimal Thumb routine that restores the caller's pre-switch stack
 * and returns.  The loader pivots SP to SRAM+0x2a3f0 before the call
 * (0x68e8040 = "mov sp,r0; bx lr") and expects the helper to put SP
 * back on the caller's frame before returning: the continuation
 * 0x644fae8 reads its locals through SP.  A plain "bx lr" leaves
 * SP on the SRAM stack, so the caller's epilogue pops zeroes and
 * cpu0 restarts from the reset vector, re-running the SMP
 * rendezvous and wedging the boot.  The stub below is:
 *
 *   ldr r0, =0x099b5f40
 *   ldr r1, =0x0644fc25
 *   cmp lr, r1
 *   bne 1f
 *   mov sp, r0
 * 1: bx lr
 *
 * The loader calls the helper twice.  The first call (lr=0x644fabd)
 * must leave SP on the SRAM frame so the continuation reads the
 * helper's OUT parameters (zeroed here); the second call
 * (lr=0x644fc25) must restore SP to the caller's frame so the
 * epilogue at 0x644fc24 pops the real continuation (0x63c88ab).
 * 0x099b5f40 is the caller's frame base measured at the pivot
 * (SP before 0x68e8040); it is 0x108 above the thread's saved
 * dispatch SP (TCB+8 = 0x099b5e38 in the same run).  Only the
 * uiTSK001 resource-loader path reaches this call, so the fixed
 * value is stable for the current bring-up; replace it with the
 * real blob when the resource partition is dumped.
 *
 * The overlay is transparent while SRAM holds real content (boot
 * loads through this very address): only when the entry word reads
 * back as 0xffffffff (the failed resource fill) does it answer the
 * stub.  Writes always pass through to SRAM.
 */
static uint64_t pvc03v_sram_helper_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->sram) + 0x28000;
    static const uint8_t stub[20] = {
        0x02, 0x48,             /* ldr r0, [pc, #8]  */
        0x03, 0x49,             /* ldr r1, [pc, #12] */
        0x8e, 0x45,             /* cmp lr, r1        */
        0x00, 0xd1,             /* bne 1f            */
        0x85, 0x46,             /* mov sp, r0        */
        0x70, 0x47,             /* 1: bx lr          */
        0x40, 0x5f, 0x9b, 0x09, /* 0x099b5f40        */
        0x25, 0xfc, 0x44, 0x06, /* 0x0644fc25        */
    };
    uint32_t word, vec = 0;
    uint64_t v = 0;
    unsigned i;

    address_space_read(&address_space_memory, 0x448,
                       MEMTXATTRS_UNSPECIFIED, &vec, 4);
    memcpy(&word, p, 4);
    if (vec == 0x06280000u &&
        (word == 0xffffffffu || word == 0x4606b51fu) &&
        offset < sizeof(stub)) {
        for (i = 0; i < size && offset + i < sizeof(stub); i++) {
            v |= (uint64_t)stub[offset + i] << (8 * i);
        }
        return v;
    }
    memcpy(&v, p + offset, size);
    return v;
}

static void pvc03v_sram_helper_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->sram) + 0x28000 + offset;

    memcpy(p, &value, size);
}

static const MemoryRegionOps pvc03v_sram_helper_ops = {
    .read = pvc03v_sram_helper_read,
    .write = pvc03v_sram_helper_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Bring-up: resource-stage completion status.
 *
 * The RTOS phase-3 stage processor polls a status word at 0x7c160000
 * (descriptor table entry 0 at 0x06fefaa0: status pointer 0x7c160000,
 * control pointer 0x7c1600c0; the poll loop is at 0x644f1b0 and exits
 * when bit0 and bit1 are set).  The word sits in the sysctl RAM
 * window, so plain RAM reads stay zero forever.  On real hardware the
 * resource-partition helper -- the 0x1800-byte blob at L=108 that is
 * absent from our synthetic flash image -- signals completion through
 * these bits.  Until the real resource partition can be dumped,
 * report the completion bits once the RTOS exception vectors are
 * live; boot code is unaffected because the gate fails there.
 * PVC03V_STAGE_STATUS_STUB=0 disables.
 */
#define PVC03V_STAGE_STATUS_ADDR     0x7C160000ULL
#define PVC03V_STAGE_STATUS_RAM_OFF  0x160000

static uint64_t pvc03v_stage_status_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->sysctl) +
                 PVC03V_STAGE_STATUS_RAM_OFF;
    uint32_t vec = 0;
    uint64_t v = 0;

    address_space_read(&address_space_memory, 0x448,
                       MEMTXATTRS_UNSPECIFIED, &vec, 4);
    memcpy(&v, p + offset, size);
    if (vec == 0x06280000u) {
        if (offset == 0 ||
            (offset >= 0x14 && offset <= 0x5c && (offset & 3) == 0) ||
            (offset >= 0x6c && offset <= 0x78 && (offset & 3) == 0) ||
            (offset >= 0x7c && offset <= 0x98 && (offset & 3) == 0)) {
            /* Bits 4..7 are the domain request bits written by 0x644e882;
             * bits 0..3 report the corresponding domain state back to
             * 0x644e8d6 (both power-up 0x644f1b0 and power-down 0x644e9e2). */
            return (v & ~0x0full) | ((v >> 4) & 0x0full);
        }
        if (offset >= 0xc0 && offset < 0x140) {
            /* Command registers: after the guest sets start (bit0),
             * the hardware reports accepted/done in bits 4 and 8
             * (0x644eeea); after the guest clears bit0 to stop a
             * channel (0x644ebba), bits 4 and 8 clear too. */
            return (v & 1) ? (v | 0x110u) : (v & ~0x110ull);
        }
    }
    return v;
}

static void pvc03v_stage_status_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->sysctl) +
                 PVC03V_STAGE_STATUS_RAM_OFF + offset;

    memcpy(p, &value, size);
}

static const MemoryRegionOps pvc03v_stage_status_ops = {
    .read = pvc03v_stage_status_read,
    .write = pvc03v_stage_status_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * DMP SMAPH-H OpenVG / 2D graphics engine at 0x7C168000 (size 0x3000).
 *
 * The official firmware's DMP driver (program VA 0x064c0bc0..0x064e6000)
 * submits jobs from a dedicated worker thread (FUN_064e033c -> FUN_064e066c)
 * and then waits in FUN_064e5e50 -> FUN_064c0c88 -> wai_sem(*0x06F496D4).
 * Three GIC SPIs signal completion and call isig_sem(*0x06F496D4):
 *   INTID 256 (SPI 224) -> 0x064c0bf2: command-list / 3D render done
 *       reads +0x34 (expects 0x80000000), clears +0x1020=0 and +0x1800=0
 *   INTID 257 (SPI 225) -> 0x064c0c50: surface clear/fill done
 *       reads +0x34 (expects 0x40000000), clears +0x1C=0
 *   INTID 258 (SPI 226) -> 0x064c0c28: 2D BitBLT / DMA done
 *       reads +0x34 (expects 0x04000000), clears +0xC18=0
 *
 * Disable with PVC03V_DMP_GPU=0; trace submissions with PVC03V_DMP_TRACE=1.
 */
#define PVC03V_DMP_BASE          0x7C168000ULL
#define PVC03V_DMP_SIZE          0x3000ULL
#define PVC03V_DMP_RAM_OFF       0x168000
#define PVC03V_IRQ_DMP_RENDER    (256 - 32)
#define PVC03V_IRQ_DMP_SURF      (257 - 32)
#define PVC03V_IRQ_DMP_BLT       (258 - 32)
#define PVC03V_IRQ_SENSOR_VD0    (192 - 32)
#define PVC03V_IRQ_SENSOR_VD1    (193 - 32)
#define PVC03V_IRQ_AVIO_VD_START (196 - 32)
#define PVC03V_IRQ_AVIO_VD0      (230 - 32)
#define PVC03V_IRQ_AVIO_VD0_END  (231 - 32)
#define PVC03V_IRQ_AVIO_VD1      (232 - 32)
#define PVC03V_IRQ_AVIO_VD1_END  (233 - 32)

static void pvc03v_vd_irq_lower(void *opaque)
{
    PVC03VState *s = opaque;

    if (s->vd_start_irq) {
        qemu_irq_lower(s->vd_start_irq);
    }
    if (s->vd_irq_0) {
        qemu_irq_lower(s->vd_irq_0);
    }
    if (s->vd_irq_0_end) {
        qemu_irq_lower(s->vd_irq_0_end);
    }
    if (s->vd_irq_1) {
        qemu_irq_lower(s->vd_irq_1);
    }
    if (s->vd_irq_1_end) {
        qemu_irq_lower(s->vd_irq_1_end);
    }
    if (s->sensor_vd0_irq) {
        qemu_irq_lower(s->sensor_vd0_irq);
    }
    if (s->sensor_vd1_irq) {
        qemu_irq_lower(s->sensor_vd1_irq);
    }
}

static void pvc03v_vd_irq_tick(void *opaque)
{
    PVC03VState *s = opaque;
    uint32_t vec = 0;

    address_space_read(&address_space_memory, 0x448,
                       MEMTXATTRS_UNSPECIFIED, &vec, 4);
    if (vec == 0x06280000u) {
        if ((s->vd_phase & 1u) == 0) {
            if (s->vd_start_irq) {
                qemu_irq_raise(s->vd_start_irq);
            }
            if (s->sensor_vd0_irq) {
                qemu_irq_raise(s->sensor_vd0_irq);
            }
        } else {
            if (s->vd_irq_0) {
                qemu_irq_raise(s->vd_irq_0);
            }
            if (s->vd_irq_0_end) {
                qemu_irq_raise(s->vd_irq_0_end);
            }
            if (s->vd_irq_1) {
                qemu_irq_raise(s->vd_irq_1);
            }
            if (s->vd_irq_1_end) {
                qemu_irq_raise(s->vd_irq_1_end);
            }
            if (s->sensor_vd1_irq) {
                qemu_irq_raise(s->sensor_vd1_irq);
            }
        }
        s->vd_phase++;
        timer_mod_ns(s->vd_irq_lower_timer,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50000);
    }
    /* 16 ms half-frame (~31 Hz full frame):
     *   phase 0 = AVIO VD start (196) + sensor SOF (192),
     *   phase 1 = AVIO VD advance/end (230..233) + sensor EOF (193). */
    timer_mod(s->vd_irq_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 16);
}

static void pvc03v_rtos_prearm_flg(uint32_t handle_va, uint32_t mask)
{
    uint32_t handle = 0, obj = 0, flags = 0;

    address_space_read(&address_space_memory, handle_va,
                       MEMTXATTRS_UNSPECIFIED, &handle, 4);
    if (handle >= 1u && handle <= 0x7FFEu) {
        address_space_read(&address_space_memory,
                           0x08E18D80u + 4u * handle - 4u,
                           MEMTXATTRS_UNSPECIFIED, &obj, 4);
        if (obj >= 0x08000000u && obj < 0x0D000000u && (obj & 3u) == 0) {
            address_space_read(&address_space_memory, obj + 8u,
                               MEMTXATTRS_UNSPECIFIED, &flags, 4);
            if ((flags & mask) != mask) {
                flags |= mask;
                address_space_write(&address_space_memory, obj + 8u,
                                    MEMTXATTRS_UNSPECIFIED, &flags, 4);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* DMP SMAPH-H OpenVG command-list rasterizer                         */
/* ------------------------------------------------------------------ */

typedef struct {
    float x0, y0, x1, y1;
    int8_t dir;
} DmpEdge;

typedef struct {
    DmpEdge *data;
    size_t count;
    size_t cap;
} DmpEdgeList;

typedef struct {
    float x;
    int8_t dir;
} DmpXHit;

static float dmp_f24(uint32_t v)
{
    uint32_t mag = v & 0x7fffffu;
    int exp;
    float mant;

    if (mag == 0) {
        return 0.0f;
    }
    exp = (int)((v >> 16) & 0x7fu) - 63;
    mant = 1.0f + (float)(v & 0xffffu) * (1.0f / 65536.0f);
    return ldexpf((v & 0x800000u) ? -mant : mant, exp);
}

static uint32_t dmp_apply_reg(uint32_t *regs, size_t nregs,
                              uint32_t cmd, uint32_t val, uint32_t *out_reg)
{
    uint32_t mask = (cmd >> 16) & 0xfu;
    uint32_t reg = cmd & 0xffffu;
    uint32_t bmask = 0;

    if (out_reg) {
        *out_reg = reg;
    }
    if (reg >= nregs) {
        return 0;
    }
    if (mask & 1u) { bmask |= 0x000000ffu; }
    if (mask & 2u) { bmask |= 0x0000ff00u; }
    if (mask & 4u) { bmask |= 0x00ff0000u; }
    if (mask & 8u) { bmask |= 0xff000000u; }
    regs[reg] = (regs[reg] & ~bmask) | (val & bmask);
    return regs[reg];
}

static void dmp_edges_push(DmpEdgeList *el, float x0, float y0, float x1, float y1)
{
    if (fabsf(y1 - y0) < 1e-5f) {
        return;
    }
    if (el->count == el->cap) {
        el->cap = el->cap ? el->cap * 2 : 1024;
        el->data = g_realloc_n(el->data, el->cap, sizeof(DmpEdge));
    }
    el->data[el->count++] = (DmpEdge){
        .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1,
        .dir = (y1 > y0) ? 1 : -1,
    };
}

static void dmp_edges_poly(DmpEdgeList *el, const float *px, const float *py, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        int j = (i + 1) % n;
        dmp_edges_push(el, px[i], py[i], px[j], py[j]);
    }
}

static void dmp_edges_stroke_seg(DmpEdgeList *el,
                                 float x0, float y0, float x1, float y1,
                                 float hw)
{
    static const float c8[8] = {
        1.0f, 0.70710678f, 0.0f, -0.70710678f,
        -1.0f, -0.70710678f, 0.0f, 0.70710678f,
    };
    static const float s8[8] = {
        0.0f, 0.70710678f, 1.0f, 0.70710678f,
        0.0f, -0.70710678f, -1.0f, -0.70710678f,
    };
    float dx = x1 - x0;
    float dy = y1 - y0;
    float d = hypotf(dx, dy);
    float nx, ny;
    float qx[4], qy[4], cx[8], cy[8];
    int k;

    if (d < 1e-4f || hw <= 0.0f) {
        return;
    }
    nx = -dy / d * hw;
    ny = dx / d * hw;
    qx[0] = x0 + nx; qy[0] = y0 + ny;
    qx[1] = x1 + nx; qy[1] = y1 + ny;
    qx[2] = x1 - nx; qy[2] = y1 - ny;
    qx[3] = x0 - nx; qy[3] = y0 - ny;
    dmp_edges_poly(el, qx, qy, 4);

    for (k = 0; k < 8; k++) {
        cx[k] = x0 + hw * c8[k];
        cy[k] = y0 + hw * s8[k];
    }
    dmp_edges_poly(el, cx, cy, 8);
    for (k = 0; k < 8; k++) {
        cx[k] = x1 + hw * c8[k];
        cy[k] = y1 + hw * s8[k];
    }
    dmp_edges_poly(el, cx, cy, 8);
}

static void dmp_edges_quad(DmpEdgeList *el, bool is_stroke, float hw,
                           float x0, float y0, float cx, float cy,
                           float x1, float y1)
{
    int steps = is_stroke ? 6 : 8;
    float px = x0, py = y0;
    int i;

    for (i = 1; i <= steps; i++) {
        float t = (float)i / (float)steps;
        float mt = 1.0f - t;
        float nx = mt * mt * x0 + 2.0f * mt * t * cx + t * t * x1;
        float ny = mt * mt * y0 + 2.0f * mt * t * cy + t * t * y1;
        if (is_stroke) {
            dmp_edges_stroke_seg(el, px, py, nx, ny, hw);
        } else {
            dmp_edges_push(el, px, py, nx, ny);
        }
        px = nx;
        py = ny;
    }
}

static void dmp_edges_cubic(DmpEdgeList *el,
                            float x0, float y0, float x1, float y1,
                            float x2, float y2, float x3, float y3)
{
    int steps = 8;
    float px = x0, py = y0;
    int i;

    for (i = 1; i <= steps; i++) {
        float t = (float)i / (float)steps;
        float mt = 1.0f - t;
        float mt2 = mt * mt;
        float t2 = t * t;
        float nx = mt2 * mt * x0 + 3.0f * mt2 * t * x1 +
                   3.0f * mt * t2 * x2 + t2 * t * x3;
        float ny = mt2 * mt * y0 + 3.0f * mt2 * t * y1 +
                   3.0f * mt * t2 * y2 + t2 * t * y3;
        dmp_edges_push(el, px, py, nx, ny);
        px = nx;
        py = ny;
    }
}

static int dmp_xhit_cmp(const void *a, const void *b)
{
    float ax = ((const DmpXHit *)a)->x;
    float bx = ((const DmpXHit *)b)->x;
    return (ax < bx) ? -1 : (ax > bx ? 1 : 0);
}

static inline uint32_t dmp_sample_tex(const uint8_t *ram, uint32_t tex_off,
                                      uint32_t tex_w, uint32_t tex_h,
                                      uint32_t tex_stride, float u, float v)
{
    int tx, ty;
    uint32_t px;

    if (tex_w == 0 || tex_h == 0 || tex_stride == 0) {
        return 0x60646cffu;
    }
    tx = (int)(u * (float)tex_w);
    ty = (int)(v * (float)tex_h);
    if (tx < 0) { tx = 0; }
    if (tx >= (int)tex_w) { tx = (int)tex_w - 1; }
    if (ty < 0) { ty = 0; }
    if (ty >= (int)tex_h) { ty = (int)tex_h - 1; }
    /* Offscreen DMP icon surfaces are also rasterized top-down into DDR
     * (fb_y = fb_h - 1 - y), so OpenVG v=0 (bottom) lives at DDR row tex_h-1. */
    ty = (int)tex_h - 1 - ty;
    if ((uint64_t)tex_off + ((uint64_t)ty * tex_stride + (uint64_t)tx) * 4ULL + 4ULL >
        PVC03V_RAM_SIZE) {
        return 0x60646cffu;
    }
    memcpy(&px, ram + tex_off + ((size_t)ty * tex_stride + (size_t)tx) * 4u, 4);
    /* DMP SMAPH-H surface format 6: 0xRRGGBBAA (LE bytes [A, B, G, R]), top-down. */
    return px;
}

static void pvc03v_dmp_raster_strip(PVC03VState *s, const DmpEdgeList *el,
                                    const uint32_t *r1, const uint32_t *r2)
{
    uint32_t fb_pa = r2[0x01a4] & 0x3fffffffu;
    uint32_t fb_dims = r2[0x01a3];
    uint32_t fb_w = fb_dims & 0xffffu;
    uint32_t fb_h = (fb_dims >> 16) & 0xffffu;
    uint32_t a4 = r2[0x00a4] & 0xffffu;
    uint32_t a5 = r2[0x00a5];
    uint32_t r83 = r1[0x0083];
    bool aa4 = (r1[0x0060] & 2u) != 0;
    bool is_stroke = (r1[0x0060] & 0x100u) == 0;
    uint32_t h_strip = ((r83 >> 16) & 0xffffu) / (aa4 ? 4u : 1u);
    bool rule_eo = is_stroke ? false : ((a5 & 0x100u) == 0);
    int sx0 = 0, sy0 = 0, sx1, sy1;
    int y_start, y_end, y, sub;
    uint32_t paint_mode = r2[0x0184] & 0x0fu;
    bool blend_over = (r2[0x01a5] & 1u) != 0;
    bool scissor_en = (r2[0x0115] & 1u) != 0;
    uint32_t scissor_cnt = scissor_en ? (r2[0x0100] & 0xffu) : 0u;
    int sc_x0[32], sc_x1[32], sc_y0[32], sc_y1[32];
    uint32_t solid = r2[0x0185];
    uint32_t tex_off = r2[0x0155] & 0x3fffffffu;
    uint32_t tex_w = (r2[0x0158] >> 16) & 0xffffu;
    uint32_t tex_h = r2[0x0158] & 0xffffu;
    uint32_t tex_stride = (r2[0x0152] >> 16) & 0xffffu;
    float tm[6] = { 0 }, gm[6] = { 0 };
    uint32_t *fb;
    uint8_t *cov;
    DmpXHit *hits = NULL;
    size_t hits_cap = 0;

    if (!s->ram_ptr || fb_w == 0 || fb_h == 0 || fb_w > 2048 || fb_h > 2048) {
        return;
    }
    if ((uint64_t)fb_pa + (uint64_t)fb_w * fb_h * 4ULL > PVC03V_RAM_SIZE) {
        return;
    }
    if (fb_w >= 960 && fb_h >= 640) {
        s->dmp_fb_pa = fb_pa;
        s->dmp_fb_w = fb_w;
        s->dmp_fb_h = fb_h;
        s->dmp_fb_active = true;
    }

    if (el->count == 0 || h_strip == 0) {
        return;
    }

    sx1 = (int)fb_w - 1;
    sy1 = (int)fb_h - 1;
    if (scissor_en) {
        uint32_t si;
        if (scissor_cnt == 0) {
            return;
        }
        if (scissor_cnt > 32u) {
            scissor_cnt = 32u;
        }
        sx0 = (int)fb_w;
        sy0 = (int)fb_h;
        sx1 = -1;
        sy1 = -1;
        for (si = 0; si < scissor_cnt; si++) {
            uint32_t c0 = r2[0x00c0 + si * 2u];
            uint32_t c1 = r2[0x00c1 + si * 2u];
            int rx0 = MAX(0, (int)(c0 & 0xffffu));
            int rx1 = MIN((int)fb_w - 1, (int)((c0 >> 16) & 0xffffu));
            int ry0 = MAX(0, (int)(c1 & 0xffffu));
            int ry1 = MIN((int)fb_h - 1, (int)((c1 >> 16) & 0xffffu));
            sc_x0[si] = rx0;
            sc_x1[si] = rx1;
            sc_y0[si] = ry0;
            sc_y1[si] = ry1;
            if (rx0 <= rx1 && ry0 <= ry1) {
                sx0 = MIN(sx0, rx0);
                sx1 = MAX(sx1, rx1);
                sy0 = MIN(sy0, ry0);
                sy1 = MAX(sy1, ry1);
            }
        }
    }
    y_start = MAX(sy0, (int)a4);
    y_end = MIN(sy1 + 1, (int)(a4 + h_strip));
    if (s->dmp_trace) {
        float ex0 = 1e9f, ey0 = 1e9f, ex1 = -1e9f, ey1 = -1e9f;
        for (size_t ti = 0; ti < el->count; ti++) {
            const DmpEdge *te = &el->data[ti];
            ex0 = MIN(ex0, MIN(te->x0, te->x1));
            ex1 = MAX(ex1, MAX(te->x0, te->x1));
            ey0 = MIN(ey0, MIN(te->y0, te->y1));
            ey1 = MAX(ey1, MAX(te->y0, te->y1));
        }
        fprintf(stderr,
                "[dmp] strip fb=0x%08x clip=%d..%d x=%d..%d edges=%zu"
                " geom=(%.1f,%.1f)-(%.1f,%.1f) paint=%u"
                " solid=0x%08x a4=%u a5=0x%08x r83=0x%08x blend=%u\n",
                fb_pa, y_start, y_end - 1, sx0, sx1, el->count,
                ex0, ey0, ex1, ey1,
                paint_mode, solid, a4, a5, r83, blend_over);
    }
    if (y_start >= y_end || sx0 > sx1) {
        return;
    }

    if (paint_mode == 2u) {
        tm[0] = dmp_f24(r2[0x010c]); tm[1] = dmp_f24(r2[0x010d]); tm[2] = dmp_f24(r2[0x010e]);
        tm[3] = dmp_f24(r2[0x010f]); tm[4] = dmp_f24(r2[0x0110]); tm[5] = dmp_f24(r2[0x0111]);
    } else if (paint_mode == 0u) {
        gm[0] = dmp_f24(r2[0x0103]); gm[1] = dmp_f24(r2[0x0104]); gm[2] = dmp_f24(r2[0x0105]);
        gm[3] = dmp_f24(r2[0x0106]); gm[4] = dmp_f24(r2[0x0107]); gm[5] = dmp_f24(r2[0x0108]);
    }

    fb = (uint32_t *)(s->ram_ptr + fb_pa);
    cov = g_malloc(fb_w);
    sub = aa4 ? 2 : 1;

    for (y = y_start; y < y_end; y++) {
        int sy;
        int min_x = (int)fb_w, max_x = -1;

        memset(cov + sx0, 0, (size_t)(sx1 - sx0 + 1));
        for (sy = 0; sy < sub; sy++) {
            float yy = (float)y + ((float)sy + 0.5f) / (float)sub;
            size_t nhits = 0, ei, hi;
            int winding = 0;

            for (ei = 0; ei < el->count; ei++) {
                const DmpEdge *e = &el->data[ei];
                if ((e->y0 <= yy && yy < e->y1) || (e->y1 <= yy && yy < e->y0)) {
                    float t = (yy - e->y0) / (e->y1 - e->y0);
                    float ix = e->x0 + t * (e->x1 - e->x0);
                    if (nhits == hits_cap) {
                        hits_cap = hits_cap ? hits_cap * 2 : 128;
                        hits = g_realloc_n(hits, hits_cap, sizeof(DmpXHit));
                    }
                    hits[nhits++] = (DmpXHit){ .x = ix, .dir = e->dir };
                }
            }
            if (nhits < 2) {
                continue;
            }
            qsort(hits, nhits, sizeof(DmpXHit), dmp_xhit_cmp);
            for (hi = 0; hi + 1 < nhits; hi++) {
                winding += hits[hi].dir;
                if (rule_eo ? ((winding & 1) != 0) : (winding != 0)) {
                    int ix0 = (int)(hits[hi].x + 0.5f);
                    int ix1 = (int)(hits[hi + 1].x + 0.5f);
                    int x;
                    if (ix0 < sx0) { ix0 = sx0; }
                    if (ix1 > sx1 + 1) { ix1 = sx1 + 1; }
                    if (ix0 < ix1) {
                        if (ix0 < min_x) { min_x = ix0; }
                        if (ix1 - 1 > max_x) { max_x = ix1 - 1; }
                        for (x = ix0; x < ix1; x++) {
                            cov[x]++;
                        }
                    }
                }
            }
        }
        if (min_x <= max_x) {
            /* Real DMP SMAPH-H hardware writes OpenVG y into top-down DDR row
             * (fb_h - 1 - y), mapping active OpenVG viewport y=128..767 to DDR
             * rows 0..639 (verified directly on live LUMIX DC-S5 0x8DA0A800). */
            uint32_t fb_y = (fb_h - 1u) - (uint32_t)y;
            uint32_t *row = fb + (size_t)fb_y * fb_w;
            int x;
            for (x = min_x; x <= max_x; x++) {
                uint8_t c = cov[x];
                uint32_t src_col, sa, sr, sg, sb, ea;
                if (c == 0) {
                    continue;
                }
                if (scissor_cnt > 1u) {
                    uint32_t si;
                    bool inside = false;
                    for (si = 0; si < scissor_cnt; si++) {
                        if (x >= sc_x0[si] && x <= sc_x1[si] &&
                            y >= sc_y0[si] && y <= sc_y1[si]) {
                            inside = true;
                            break;
                        }
                    }
                    if (!inside) {
                        continue;
                    }
                }
                if (paint_mode == 2u) {
                    float u = tm[0] * (float)x + tm[1] * (float)y + tm[2];
                    float v = tm[3] * (float)x + tm[4] * (float)y + tm[5];
                    src_col = dmp_sample_tex(s->ram_ptr, tex_off,
                                             tex_w, tex_h, tex_stride, u, v);
                    sr = (src_col >> 24) & 0xffu;
                    sg = (src_col >> 16) & 0xffu;
                    sb = (src_col >> 8) & 0xffu;
                    sa = src_col & 0xffu;
                } else {
                    if (paint_mode == 0u) {
                        float t = gm[0] * (float)x + gm[1] * (float)y + gm[2];
                        int gi;
                        if (t == 0.0f && (gm[3] != 0.0f || gm[4] != 0.0f)) {
                            t = gm[3] * (float)x + gm[4] * (float)y + gm[5];
                        }
                        gi = (int)(t * 255.0f + 0.5f);
                        if (gi < 0) { gi = 0; }
                        if (gi > 255) { gi = 255; }
                        src_col = s->dmp_grad_lut[gi];
                    } else {
                        src_col = solid;
                    }
                    /* DMP solid/gradient register is 0xAABBGGRR; surface format 6
                     * in DDR is 0xRRGGBBAA (LE bytes [A, B, G, R]). */
                    sa = (src_col >> 24) & 0xffu;
                    sb = (src_col >> 16) & 0xffu;
                    sg = (src_col >> 8) & 0xffu;
                    sr = src_col & 0xffu;
                }
                ea = (sa * c) / (uint32_t)sub;
                if (!blend_over) {
                    row[x] = (sr << 24) | (sg << 16) | (sb << 8) | ea;
                } else if (ea == 255u) {
                    row[x] = (sr << 24) | (sg << 16) | (sb << 8) | 0xffu;
                } else if (ea > 0u) {
                    uint32_t dst = row[x];
                    uint32_t dr = (dst >> 24) & 0xffu;
                    uint32_t dg = (dst >> 16) & 0xffu;
                    uint32_t db = (dst >> 8) & 0xffu;
                    uint32_t da = dst & 0xffu;
                    uint32_t inv = 255u - ea;
                    uint32_t or_ = (sr * ea + dr * inv) / 255u;
                    uint32_t og_ = (sg * ea + dg * inv) / 255u;
                    uint32_t ob_ = (sb * ea + db * inv) / 255u;
                    uint32_t oa_ = ea + (da * inv) / 255u;
                    row[x] = (or_ << 24) | (og_ << 16) | (ob_ << 8) | oa_;
                }
            }
        }
    }

    g_free(cov);
    g_free(hits);
}

static void pvc03v_dmp_execute_render(PVC03VState *s)
{
    uint32_t l1_pa = s->dmp_regs[0x10d4 / 4] & 0x3fffffffu;
    uint32_t l1_len = s->dmp_regs[0x10dc / 4] * 8u;
    uint32_t l2_pa = s->dmp_regs[0x10e4 / 4] & 0x3fffffffu;
    uint32_t l2_len = s->dmp_regs[0x10ec / 4] * 8u;
    const uint8_t *b1, *b2;
    uint32_t p1 = 0, p2 = 0;
    DmpEdgeList el = { 0 };
    float cx = 0.0f, cy = 0.0f;

    if (!s->ram_ptr || l1_len == 0 || l2_len == 0) {
        return;
    }
    if ((uint64_t)l1_pa + l1_len > PVC03V_RAM_SIZE ||
        (uint64_t)l2_pa + l2_len > PVC03V_RAM_SIZE) {
        return;
    }
    b1 = s->ram_ptr + l1_pa;
    b2 = s->ram_ptr + l2_pa;

    while (p1 + 4u <= l1_len) {
        uint32_t w;
        uint32_t top;

        memcpy(&w, b1 + p1, 4);
        top = w >> 24;
        if (top == 0x40u && p1 + 8u <= l1_len) {
            uint32_t val, reg = 0;
            memcpy(&val, b1 + p1 + 4, 4);
            dmp_apply_reg(s->dmp_c1_regs, ARRAY_SIZE(s->dmp_c1_regs), w, val, &reg);
            p1 += 8u;
            if (reg == 0x007cu && val != 0) {
                /* Advance cmd2 until matching 0x01a6 kick. */
                bool kicked = false;
                while (p2 + 4u <= l2_len) {
                    uint32_t w2;
                    memcpy(&w2, b2 + p2, 4);
                    if ((w2 >> 24) == 0x40u && p2 + 8u <= l2_len) {
                        uint32_t v2, reg2 = 0;
                        memcpy(&v2, b2 + p2 + 4, 4);
                        dmp_apply_reg(s->dmp_c2_regs, ARRAY_SIZE(s->dmp_c2_regs),
                                      w2, v2, &reg2);
                        p2 += 8u;
                        if (reg2 == 0x016bu) {
                            s->dmp_grad_idx = 0;
                        } else if (reg2 == 0x016cu && s->dmp_grad_idx < 256u) {
                            s->dmp_grad_lut[s->dmp_grad_idx++] = v2;
                        } else if (reg2 == 0x01a6u && v2 != 0) {
                            kicked = true;
                            break;
                        }
                    } else {
                        p2 += 4u;
                    }
                }
                if (kicked) {
                    /*
                     * Skip mask-surface rendering jobs (0x0660bcb0 sets bit 8
                     * in cmd2 regs 0x0184 and 0x01a0 when targeting the OpenVG
                     * mask buffer rather than a color framebuffer).  Normal
                     * color-surface vgClear jobs (including solid=0xff010101
                     * menu clears) proceed directly to rasterization.
                     */
                    bool mask_job = ((s->dmp_c2_regs[0x01a0] & 0x100u) != 0) ||
                                    ((s->dmp_c2_regs[0x0184] & 0x100u) != 0);

                    if (s->dmp_trace && mask_job) {
                        fprintf(stderr,
                                "[dmp] skip mask-target fb=0x%08x r1a0=0x%x r184=0x%x edges=%zu\n",
                                s->dmp_c2_regs[0x01a4], s->dmp_c2_regs[0x01a0],
                                s->dmp_c2_regs[0x0184], el.count);
                    }
                    if (!mask_job) {
                        pvc03v_dmp_raster_strip(s, &el, s->dmp_c1_regs,
                                                s->dmp_c2_regs);
                    }
                }
                el.count = 0;
            }
        } else if (top == 0x28u && p1 + 12u <= l1_len) {
            float xy[2];
            float m00 = dmp_f24(s->dmp_c1_regs[0x40]);
            float m10 = dmp_f24(s->dmp_c1_regs[0x41]);
            float m01 = dmp_f24(s->dmp_c1_regs[0x43]);
            float m11 = dmp_f24(s->dmp_c1_regs[0x44]);
            float m02 = dmp_f24(s->dmp_c1_regs[0x46]);
            float m12 = dmp_f24(s->dmp_c1_regs[0x47]);
            memcpy(xy, b1 + p1 + 4, 8);
            cx = m00 * xy[0] + m01 * xy[1] + m02;
            cy = m10 * xy[0] + m11 * xy[1] + m12;
            p1 += 12u;
        } else if (top == 0x29u && p1 + 12u <= l1_len) {
            float xy[2], nx, ny;
            float m00 = dmp_f24(s->dmp_c1_regs[0x40]);
            float m10 = dmp_f24(s->dmp_c1_regs[0x41]);
            float m01 = dmp_f24(s->dmp_c1_regs[0x43]);
            float m11 = dmp_f24(s->dmp_c1_regs[0x44]);
            float m02 = dmp_f24(s->dmp_c1_regs[0x46]);
            float m12 = dmp_f24(s->dmp_c1_regs[0x47]);
            bool is_stroke = (s->dmp_c1_regs[0x60] & 0x100u) == 0;
            memcpy(xy, b1 + p1 + 4, 8);
            nx = m00 * xy[0] + m01 * xy[1] + m02;
            ny = m10 * xy[0] + m11 * xy[1] + m12;
            if (is_stroke) {
                dmp_edges_stroke_seg(&el, cx, cy, nx, ny, dmp_f24(s->dmp_c1_regs[0x69]));
            } else {
                dmp_edges_push(&el, cx, cy, nx, ny);
            }
            cx = nx;
            cy = ny;
            p1 += 12u;
        } else if (top == 0x30u && p1 + 20u <= l1_len) {
            float q[4], qtx, qty, nx, ny;
            float m00 = dmp_f24(s->dmp_c1_regs[0x40]);
            float m10 = dmp_f24(s->dmp_c1_regs[0x41]);
            float m01 = dmp_f24(s->dmp_c1_regs[0x43]);
            float m11 = dmp_f24(s->dmp_c1_regs[0x44]);
            float m02 = dmp_f24(s->dmp_c1_regs[0x46]);
            float m12 = dmp_f24(s->dmp_c1_regs[0x47]);
            bool is_stroke = (s->dmp_c1_regs[0x60] & 0x100u) == 0;
            memcpy(q, b1 + p1 + 4, 16);
            qtx = m00 * q[0] + m01 * q[1] + m02;
            qty = m10 * q[0] + m11 * q[1] + m12;
            nx = m00 * q[2] + m01 * q[3] + m02;
            ny = m10 * q[2] + m11 * q[3] + m12;
            dmp_edges_quad(&el, is_stroke, dmp_f24(s->dmp_c1_regs[0x69]),
                           cx, cy, qtx, qty, nx, ny);
            cx = nx;
            cy = ny;
            p1 += 20u;
        } else if (top == 0x31u && p1 + 28u <= l1_len) {
            float c[6];
            float m00 = dmp_f24(s->dmp_c1_regs[0x40]);
            float m10 = dmp_f24(s->dmp_c1_regs[0x41]);
            float m01 = dmp_f24(s->dmp_c1_regs[0x43]);
            float m11 = dmp_f24(s->dmp_c1_regs[0x44]);
            float m02 = dmp_f24(s->dmp_c1_regs[0x46]);
            float m12 = dmp_f24(s->dmp_c1_regs[0x47]);
            float x1, y1, x2, y2, x3, y3;
            bool is_stroke = (s->dmp_c1_regs[0x60] & 0x100u) == 0;
            memcpy(c, b1 + p1 + 4, 24);
            x1 = m00 * c[0] + m01 * c[1] + m02; y1 = m10 * c[0] + m11 * c[1] + m12;
            x2 = m00 * c[2] + m01 * c[3] + m02; y2 = m10 * c[2] + m11 * c[3] + m12;
            x3 = m00 * c[4] + m01 * c[5] + m02; y3 = m10 * c[4] + m11 * c[5] + m12;
            if (!is_stroke) {
                dmp_edges_cubic(&el, cx, cy, x1, y1, x2, y2, x3, y3);
            } else {
                float hw = dmp_f24(s->dmp_c1_regs[0x69]);
                float px = cx, py = cy;
                int si;
                for (si = 1; si <= 6; si++) {
                    float t = (float)si / 6.0f, mt = 1.0f - t;
                    float nx = mt*mt*mt*cx + 3.0f*mt*mt*t*x1 + 3.0f*mt*t*t*x2 + t*t*t*x3;
                    float ny = mt*mt*mt*cy + 3.0f*mt*mt*t*y1 + 3.0f*mt*t*t*y2 + t*t*t*y3;
                    dmp_edges_stroke_seg(&el, px, py, nx, ny, hw);
                    px = nx; py = ny;
                }
            }
            cx = x3;
            cy = y3;
            p1 += 28u;
        } else if (top == 0x33u && p1 + 36u <= l1_len) {
            bool is_stroke = (s->dmp_c1_regs[0x60] & 0x100u) == 0;
            if (!is_stroke) {
                float c[8];
                float m00 = dmp_f24(s->dmp_c1_regs[0x40]);
                float m10 = dmp_f24(s->dmp_c1_regs[0x41]);
                float m01 = dmp_f24(s->dmp_c1_regs[0x43]);
                float m11 = dmp_f24(s->dmp_c1_regs[0x44]);
                float m02 = dmp_f24(s->dmp_c1_regs[0x46]);
                float m12 = dmp_f24(s->dmp_c1_regs[0x47]);
                float x0, y0, x1, y1, x2, y2, x3, y3;
                memcpy(c, b1 + p1 + 4, 32);
                x0 = m00 * c[0] + m01 * c[1] + m02; y0 = m10 * c[0] + m11 * c[1] + m12;
                x1 = m00 * c[2] + m01 * c[3] + m02; y1 = m10 * c[2] + m11 * c[3] + m12;
                x2 = m00 * c[4] + m01 * c[5] + m02; y2 = m10 * c[4] + m11 * c[5] + m12;
                x3 = m00 * c[6] + m01 * c[7] + m02; y3 = m10 * c[6] + m11 * c[7] + m12;
                dmp_edges_cubic(&el, x0, y0, x1, y1, x2, y2, x3, y3);
                cx = x3;
                cy = y3;
            }
            p1 += 36u;
        } else if ((top == 0x2au || top == 0x2bu || top == 0x2cu) &&
                   p1 + 12u <= l1_len) {
            p1 += 12u;
        } else {
            p1 += 4u;
        }
    }

    /* Drain any trailing cmd2 register writes after the final kick. */
    while (p2 + 4u <= l2_len) {
        uint32_t w2;
        memcpy(&w2, b2 + p2, 4);
        if ((w2 >> 24) == 0x40u && p2 + 8u <= l2_len) {
            uint32_t v2, reg2 = 0;
            memcpy(&v2, b2 + p2 + 4, 4);
            dmp_apply_reg(s->dmp_c2_regs, ARRAY_SIZE(s->dmp_c2_regs), w2, v2, &reg2);
            p2 += 8u;
        } else {
            p2 += 4u;
        }
    }

    g_free(el.data);
}

static void pvc03v_dmp_complete(void *opaque)
{
    PVC03VState *s = opaque;

    if (s->dmp_pending & 1u) {
        s->dmp_pending &= ~1u;
        /* The DMP color buffer (0x8DA0A800, 1024x768x4) overlaps OSD
         * Plane A (0x8DC00000).  Keep the factory self-test pattern
         * bit-exact: skip command-list execution while it is enabled. */
        if (s->osd_selftest_timer == NULL) {
            pvc03v_dmp_execute_render(s);
        }
        s->dmp_regs[0x34 / 4] = 0x80000000u;
        /*
         * Pre-arm the OSD VD flip event flag (*0x06F49728, flgid=9, bits 0|1)
         * when the LCD VD shim is enabled: the UI render thread (0x07289500)
         * clears flgid=9 before eglSwapBuffers and waits on it at 0x06508346
         * immediately after eglSwapBuffers returns.
         */
        if (s->lcd_vd_timer != NULL) {
            pvc03v_rtos_prearm_flg(0x06F49728u, 0x3u);
        }
        if (s->dmp_trace) {
            fprintf(stderr,
                    "[dmp] irq render #%" PRIu32 " l1=0x%08x(0x%x) l2=0x%08x(0x%x)\n",
                    s->dmp_job_count,
                    s->dmp_regs[0x10d4 / 4], s->dmp_regs[0x10dc / 4],
                    s->dmp_regs[0x10e4 / 4], s->dmp_regs[0x10ec / 4]);
        }
        qemu_irq_raise(s->dmp_irq_render);
    } else if (s->dmp_pending & 2u) {
        s->dmp_pending &= ~2u;
        s->dmp_regs[0x34 / 4] = 0x04000000u;
        if (s->dmp_trace) {
            fprintf(stderr,
                    "[dmp] irq blt    #%" PRIu32 " src=0x%08x dst=0x%08x c08=0x%08x c0c=0x%08x c10=0x%08x\n",
                    s->dmp_job_count,
                    s->dmp_regs[0x0c00 / 4], s->dmp_regs[0x0c04 / 4],
                    s->dmp_regs[0x0c08 / 4], s->dmp_regs[0x0c0c / 4],
                    s->dmp_regs[0x0c10 / 4]);
        }
        qemu_irq_raise(s->dmp_irq_blt);
    } else if (s->dmp_pending & 4u) {
        s->dmp_pending &= ~4u;
        if (s->osd_selftest_timer == NULL && s->ram_ptr) {
            uint32_t s_pa = s->dmp_regs[0x0010 / 4] & 0x3fffffffu;
            uint32_t e_pa = s->dmp_regs[0x0014 / 4] & 0x3fffffffu;
            uint32_t fill = s->dmp_regs[0x0018 / 4];
            if (e_pa > s_pa && e_pa <= PVC03V_RAM_SIZE &&
                (e_pa - s_pa) <= 0x400000u) {
                if (fill == 0u) {
                    memset(s->ram_ptr + s_pa, 0, e_pa - s_pa);
                } else {
                    uint32_t *p = (uint32_t *)(s->ram_ptr + s_pa);
                    uint32_t n = (e_pa - s_pa) / 4u;
                    for (uint32_t i = 0; i < n; i++) {
                        p[i] = fill;
                    }
                }
            }
        }
        s->dmp_regs[0x34 / 4] = 0x40000000u;
        if (s->dmp_trace) {
            fprintf(stderr,
                    "[dmp] irq surf   #%" PRIu32 " r10=0x%08x r14=0x%08x r18=0x%08x r1c=0x%08x\n",
                    s->dmp_job_count,
                    s->dmp_regs[0x0010 / 4], s->dmp_regs[0x0014 / 4],
                    s->dmp_regs[0x0018 / 4], s->dmp_regs[0x001c / 4]);
        }
        qemu_irq_raise(s->dmp_irq_surf);
    }

    if (s->dmp_pending) {
        timer_mod_ns(s->dmp_timer,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000);
    }
}

static uint64_t pvc03v_dmp_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t idx = offset >> 2;
    uint32_t shift = (offset & 3) * 8;
    uint32_t v;

    if (idx >= ARRAY_SIZE(s->dmp_regs)) {
        return 0;
    }
    v = s->dmp_regs[idx] >> shift;
    if (size < 4) {
        v &= (1u << (size * 8)) - 1u;
    }
    return v;
}

static void pvc03v_dmp_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t idx = offset >> 2;
    uint32_t shift = (offset & 3) * 8;
    uint32_t mask = (size >= 4) ? 0xffffffffu : (((1u << (size * 8)) - 1u) << shift);
    uint32_t val;

    if (idx >= ARRAY_SIZE(s->dmp_regs)) {
        return;
    }
    val = (s->dmp_regs[idx] & ~mask) | (((uint32_t)value << shift) & mask);
    s->dmp_regs[idx] = val;

    if (getenv("PVC03V_DMP_PC_TRACE") &&
        (offset == 0x10d0 || offset == 0x10e0 || offset == 0x20f0 ||
         offset == 0x0c18 || offset == 0x001c)) {
        unsigned long pc = pvc03v_gicc_writer_pc();
        unsigned long lr = current_cpu ?
            (unsigned long)ARM_CPU(current_cpu)->env.regs[14] : 0;

        fprintf(stderr, "[dmppc] pc=%08lx lr=%08lx off=%04" HWADDR_PRIx
                " val=%08x l1=%08x/%u l2=%08x/%u\n",
                pc, lr, offset, val,
                s->dmp_regs[0x10d4 / 4] & 0x3fffffffu,
                s->dmp_regs[0x10dc / 4] * 8u,
                s->dmp_regs[0x10e4 / 4] & 0x3fffffffu,
                s->dmp_regs[0x10ec / 4] * 8u);
    }

    /* Mirror into sysctl RAM so QMP pmemsave observes live register values. */
    memcpy(memory_region_get_ram_ptr(&s->sysctl) + PVC03V_DMP_RAM_OFF + (idx * 4),
           &val, 4);

    if (offset == 0x10d0 || offset == 0x10e0 || offset == 0x20f0) {
        if (val & 1u) {
            if (!(s->dmp_pending & 1u)) {
                s->dmp_job_count++;
            }
            s->dmp_pending |= 1u;
            timer_mod_ns(s->dmp_timer,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000);
        }
    } else if (offset == 0x1020 && val == 0) {
        s->dmp_regs[0x34 / 4] &= ~0x80000000u;
        qemu_irq_lower(s->dmp_irq_render);
    } else if (offset == 0x0c18) {
        if (val != 0) {
            s->dmp_job_count++;
            s->dmp_pending |= 2u;
            timer_mod_ns(s->dmp_timer,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000);
        } else {
            s->dmp_regs[0x34 / 4] &= ~0x04000000u;
            qemu_irq_lower(s->dmp_irq_blt);
        }
    } else if (offset == 0x001c) {
        if (val != 0) {
            s->dmp_job_count++;
            s->dmp_pending |= 4u;
            timer_mod_ns(s->dmp_timer,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000);
        } else {
            s->dmp_regs[0x34 / 4] &= ~0x40000000u;
            qemu_irq_lower(s->dmp_irq_surf);
        }
    }
}

static const MemoryRegionOps pvc03v_dmp_ops = {
    .read = pvc03v_dmp_read,
    .write = pvc03v_dmp_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Bring-up: firmware serial/DMA channel abort shim.
 *
 * The RTOS drives five channels through register windows based at
 * 0x7f050000 + ch*0x1000.  It queues a transfer into a software
 * channel block (base 0x9112738 + ch*0x48), then a TX-pump worker
 * clears the block's busy byte once all bytes have been pushed to the
 * data register.  The external devices behind these channels are not
 * modelled, so the pump never runs and a transfer never completes.
 * The sender then times out and runs its abort sequence: it clears
 * control bit 9 and sets bit 0 (start/idle) in the +0x30 control
 * register.  On real hardware that aborts the channel and its ISR
 * clears the busy byte.  Here the abort write performs the same
 * bookkeeping: clear the software busy byte and set the completion
 * byte at 0x8ab1212, so the sender observes completion and the boot
 * flow continues instead of spinning in the restart path.  The
 * channel's data/status registers remain the PL011 model.  Gate:
 * RTOS exception vectors live (PA 0x448).  PVC03V_CHAN_STUB=0
 * disables.
 */
#define PVC03V_CHAN_COUNT       5
#define PVC03V_CHAN_STATE_BASE  0x9112738ULL
#define PVC03V_CHAN_DONE_ADDR   0x8AB1212ULL

static uint64_t pvc03v_chan_ctl_read(void *opaque, hwaddr offset,
                                     unsigned size)
{
    PVC03VChanCtl *c = opaque;
    PVC03VState *s = c->s;
    unsigned idx = offset >> 3;

    if (idx < 4) {
        return s->chan_ctl_regs[c->ch][idx];
    }
    return 0;
}

static void pvc03v_chan_ctl_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    PVC03VChanCtl *c = opaque;
    PVC03VState *s = c->s;
    unsigned idx = offset >> 3;
    uint32_t vec = 0;

    if (idx < 4) {
        s->chan_ctl_regs[c->ch][idx] = value;
    }
    address_space_read(&address_space_memory, 0x448,
                       MEMTXATTRS_UNSPECIFIED, &vec, 4);
    if (vec != 0x06280000u) {
        return;
    }
    /*
     * Abort/idle marker: bit0 set while bit9 is clear.  The start
     * sequence sets bit9 before bit0, so only the stop sequence
     * matches.
     */
    if (offset == 0 && (value & 1) && !(value & 0x200)) {
        uint32_t busy = 0;
        uint8_t zero = 0, one = 1;
        hwaddr st = PVC03V_CHAN_STATE_BASE + c->ch * 0x48;

        address_space_read(&address_space_memory, st,
                           MEMTXATTRS_UNSPECIFIED, &busy, 1);
        if ((busy & 0xff) == 1) {
            address_space_write(&address_space_memory, st,
                                MEMTXATTRS_UNSPECIFIED, &zero, 1);
            address_space_write(&address_space_memory,
                                PVC03V_CHAN_DONE_ADDR,
                                MEMTXATTRS_UNSPECIFIED, &one, 1);
            /*
             * The external device would have replied by now; feed a
             * single ACK byte into the UART's RX path so an installed
             * RX handler runs and the service thread can finish.
             */
            if (serial_hd(c->ch)) {
                uint8_t ack = 0;
                qemu_chr_be_write(serial_hd(c->ch), &ack, 1);
            }
        }
    }
}

static const MemoryRegionOps pvc03v_chan_ctl_ops = {
    .read = pvc03v_chan_ctl_read,
    .write = pvc03v_chan_ctl_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Firmware-private serial block (0x7f040000..0x7f046000, 7 channels).
 *
 * loader3's putc/getc engine treats each channel as a 16-bit register bank:
 *   +0x04 control, +0x08 data, +0x0c status (bit0 TX ready, bit3 RX ready).
 * The channels are polled, so returning "TX always ready, no RX" is enough
 * to let the early boot code emit its diagnostics.  Data bytes are forwarded
 * to the first QEMU serial backend (the -nographic console).
 */
static uint64_t pvc03v_fwuart_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;
    unsigned ch = offset / PVC03V_FWUART_STRIDE;
    unsigned reg = (offset % PVC03V_FWUART_STRIDE) >> 2;

    if (ch >= PVC03V_FWUART_COUNT || reg >= 0x20) {
        return 0;
    }
    if ((reg << 2) == 0x0c) {
        uint8_t head = s->fwuart_rx_head[ch];
        uint8_t tail = s->fwuart_rx_tail[ch];

        /* Status bits used by loader3's serial helper:
         *   bit0 = controller ready (must be 1)
         *   bit1 = TX ready
         *   bit2 = RX data available
         *   bit3 = TX busy (must stay 0, otherwise the TX loop stalls).
         * The helper shifts status left by 29 and tests N, i.e. it polls
         * bit2 for RX, not bit3. */
        return 0x0003 | (head != tail ? 0x0004 : 0);
    }
    if ((reg << 2) == 0x08) {
        uint8_t head = s->fwuart_rx_head[ch];
        uint8_t tail = s->fwuart_rx_tail[ch];
        if (head != tail) {
            uint8_t c = s->fwuart_rx[ch][head];
            s->fwuart_rx_head[ch] = (head + 1) & 63;
            return c;
        }
        return 0;
    }
    return s->fwuart_regs[ch][reg];
}

static void pvc03v_fwuart_write(void *opaque, hwaddr offset,
                                uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    unsigned ch = offset / PVC03V_FWUART_STRIDE;
    unsigned reg = (offset % PVC03V_FWUART_STRIDE) >> 2;
    Chardev *chr;

    if (ch >= PVC03V_FWUART_COUNT || reg >= 0x20) {
        return;
    }

    if ((reg << 2) == 0x08) {
        uint8_t c = value;
        uint8_t head = s->fwuart_rx_tail[ch];
        uint8_t next = (head + 1) & 63;

        chr = serial_hd(0);
        if (chr) {
            qemu_chr_write_all(chr, &c, 1);
        }
        /* Bring-up experiment: return a zero ACK byte instead of
         * looping the command back.  Many firmware serial protocols
         * treat 0 as "ready/success"; echoing the command may look
         * like an invalid reply and trigger endless retries. */
        if (next != s->fwuart_rx_head[ch]) {
            s->fwuart_rx[ch][head] = 0;
            s->fwuart_rx_tail[ch] = next;
        }
        return;
    }
    s->fwuart_regs[ch][reg] = value;
}

static const MemoryRegionOps pvc03v_fwuart_ops = {
    .read = pvc03v_fwuart_read,
    .write = pvc03v_fwuart_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * SPI3 chip-select bridge at 0x7f081c0c.  The original RTC driver writes
 * 0x10000001 to select the register peer and 0x10000000 to deselect it.
 * The encoded value is not a plain GPIO bitmask; only these two observed
 * values are decoded.  Unknown writes are logged and leave the bus alone.
 */
static uint64_t pvc03v_spi_cs_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;

    return s->spi_cs_value;
}

static void pvc03v_spi_cs_write(void *opaque, hwaddr offset,
                                uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;

    if (value == 0x10000001u || value == 0x10000000u) {
        s->spi_cs_value = value;
        if (s->rtc_peer) {
            qemu_set_irq(qdev_get_gpio_in_named(s->rtc_peer,
                                                SSI_GPIO_CS, 0),
                         value & 1u);
        }
        if (getenv("PVC03V_RTC_TRACE")) {
            fprintf(stderr, "pvc03v.rtc: cs selected=%u encoded=0x%08x\n",
                    (unsigned)(value & 1u), (unsigned)value);
        }
    } else if (getenv("PVC03V_RTC_TRACE")) {
        fprintf(stderr,
                "pvc03v.rtc: unsupported cs-write=0x%08" PRIx64 "\n",
                value);
    }
}

static const MemoryRegionOps pvc03v_spi_cs_ops = {
    .read = pvc03v_spi_cs_read,
    .write = pvc03v_spi_cs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * Minimal NAND flash controller model for the firmware boot path.
 *
 * The loader/program poll +0x04 for command completion, +0x06 for ready,
 * +0x22 for R/B status and +0x40/+0x42 for controller ready/error.  The
 * data port at +0x1c currently returns the programmed register bytes (all
 * ones after reset); a real page stream can be added once the probe path
 * reaches it.
 */
static uint32_t pvc03v_nand_block_offset(uint32_t block)
{
    static const uint32_t off[4] = { 0, 534, 1060, 1586 };
    return block < 4 ? off[block] : PVC03V_NAND_PAGE_SIZE;
}

static uint32_t pvc03v_nand_col_to_block(uint16_t col)
{
    switch (col) {
    case 534:
        return 1;
    case 1060:
        return 2;
    case 1586:
        return 3;
    default:
        return 0;
    }
}

/* The loader issues all block commands for one batch first and only then
 * drains the 512-byte blocks, so the controller has to deliver blocks in
 * command order: a small FIFO of block offsets. */
static void pvc03v_nand_fifo_clear(PVC03VState *s)
{
    memset(s->nand_fifo, 0, sizeof(s->nand_fifo));
    s->nand_fifo_head = 0;
    s->nand_fifo_tail = 0;
    s->nand_fifo_count = 0;
    s->nand_adv_pushed = 0;
    s->nand_spare_left = 0;
    s->nand_spare_mask_b7 = false;
    s->nand_blk_active = false;
    s->nand_meta_active = false;
    s->nand_meta_pos = 0;
    s->nand_blk_pos = 0;
}

static void pvc03v_nand_fifo_push(PVC03VState *s, uint32_t off)
{
    if (s->nand_fifo_count >= 64) {
        return;
    }
    s->nand_fifo[s->nand_fifo_tail] = off;
    s->nand_fifo_tail = (s->nand_fifo_tail + 1) % 64;
    s->nand_fifo_count++;
}

static void pvc03v_nand_end_block(PVC03VState *s)
{
    s->nand_blk_active = false;
    s->nand_meta_active = false;
    s->nand_meta_pos = 0;
    s->nand_blk_pos = 0;
}

static void pvc03v_nand_wr_reset(PVC03VState *s)
{
    memset(s->nand_wr_buf, 0xff, sizeof(s->nand_wr_buf));
    s->nand_wr_pos = 0;
    s->nand_wr_active = false;
}

/* Commit the packed 4x(512+8) program stream into one physical NAND page.
 * The controller's data stream is 2080 bytes: quarter q starts at q*520 and
 * maps to physical offsets 0, 534, 1060 and 1586 (512 data + 8 user spare).
 * The final 32 bytes of the driver's 2112-byte buffer are BCH/ECC tail and
 * are not exposed by the read path, so they are intentionally ignored. */
static void pvc03v_nand_commit_page(PVC03VState *s)
{
    static const uint32_t qoff[4] = { 0, 534, 1060, 1586 };
    uint8_t *flash = memory_region_get_ram_ptr(&s->nand_flash);
    uint32_t page = s->nand_addr;
    uint64_t base = (uint64_t)page * PVC03V_NAND_PAGE_SIZE;
    unsigned q, i;

    s->nand_status_fail = false;
    if (!s->nand_writable) {
        /* Read-only emulation stays transparent to the stock firmware:
         * acknowledge and ignore so the baseline UI does not enter recovery. */
        if (pvc03v_nand_trace_enabled()) {
            fprintf(stderr, "pvc03v.nand: PROGRAM page=%u ignored "
                    "(set PVC03V_FLASH_ALLOW_WRITE=1 to enable writes)\n",
                    page);
        }
        return;
    }
    if (base + PVC03V_NAND_PAGE_SIZE > s->nand_flash_len) {
        s->nand_status_fail = true;
        fprintf(stderr, "pvc03v.nand: program page %u out of range\n", page);
        return;
    }

    for (q = 0; q < 4; q++) {
        uint32_t src = q * 520;
        uint8_t *dst = flash + base + qoff[q];

        for (i = 0; i < 520; i++) {
            dst[i] = (src + i < s->nand_wr_pos && src + i < 2080)
                     ? s->nand_wr_buf[src + i] : 0xff;
        }
    }
    if (pvc03v_nand_trace_enabled() || getenv("PVC03V_NAND_LOG_PROGRAM")) {
        fprintf(stderr, "pvc03v.nand: PROGRAM page=%u bytes=%u\n",
                page, s->nand_wr_pos);
    }
}

static void pvc03v_nand_erase_block(PVC03VState *s)
{
    uint8_t *flash = memory_region_get_ram_ptr(&s->nand_flash);
    uint32_t page = s->nand_addr;
    uint64_t base = (uint64_t)page * PVC03V_NAND_PAGE_SIZE;
    uint64_t len = 64ULL * PVC03V_NAND_PAGE_SIZE;

    s->nand_status_fail = false;
    if (!s->nand_writable) {
        if (pvc03v_nand_trace_enabled()) {
            fprintf(stderr, "pvc03v.nand: ERASE block page=%u..%u ignored "
                    "(set PVC03V_FLASH_ALLOW_WRITE=1 to enable writes)\n",
                    page, page + 63);
        }
        return;
    }
    if (base + len > s->nand_flash_len) {
        s->nand_status_fail = true;
        fprintf(stderr, "pvc03v.nand: erase block at page %u out of range\n",
                page);
        return;
    }
    /* Preserve factory bad-block marker (0x00) in page 0 spare byte 0;
     * other non-FF spare bytes (e.g. FTL/resource metadata) clear to 0xFF. */
    {
        uint8_t bad = flash[base + 512];

        memset(flash + base, 0xff, len);
        if (bad == 0x00) {
            flash[base + 512] = bad;
        }
    }
    if (pvc03v_nand_trace_enabled()) {
        fprintf(stderr, "pvc03v.nand: ERASE block page=%u..%u\n",
                page, page + 63);
    }
}

static bool pvc03v_nand_same_file(const char *a, const char *b)
{
    char ra[PATH_MAX], rb[PATH_MAX];

    if (!a || !b) {
        return false;
    }
    if (realpath(a, ra) && realpath(b, rb)) {
        return strcmp(ra, rb) == 0;
    }
    return strcmp(a, b) == 0;
}

static void pvc03v_nand_save_image(PVC03VState *s)
{
    uint8_t *flash;
    FILE *f;
    size_t want;

    if (!s->nand_save_path || !s->nand_save_path[0] || s->nand_saved) {
        return;
    }
    flash = memory_region_get_ram_ptr(&s->nand_flash);
    want = s->nand_flash_len;
    f = fopen(s->nand_save_path, "wb");
    if (!f) {
        error_report("pvc03v: could not open NAND save path '%s': %s",
                     s->nand_save_path, strerror(errno));
        return;
    }
    if (fwrite(flash, 1, want, f) != want) {
        error_report("pvc03v: short write saving NAND image '%s'",
                     s->nand_save_path);
        fclose(f);
        return;
    }
    if (fclose(f) != 0) {
        error_report("pvc03v: could not close NAND save path '%s': %s",
                     s->nand_save_path, strerror(errno));
        return;
    }
    s->nand_saved = true;
    fprintf(stderr, "pvc03v.nand: saved %zu bytes to %s\n",
            want, s->nand_save_path);
}

static void pvc03v_nand_save_notify(Notifier *notifier, void *data)
{
    PVC03VState *s = container_of(notifier, PVC03VState, nand_save_notifier);

    pvc03v_nand_save_image(s);
}

/* Debug aid (PVC03V_NAND_TRACE=1): log every controller MMIO access with
 * the PC of the accessing instruction.  Bring-up only, off by default. */
static bool pvc03v_nand_trace_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        cached = getenv("PVC03V_NAND_TRACE") != NULL;
    }
    return cached;
}

static void pvc03v_nand_trace(const char *dir, hwaddr offset,
                              uint64_t value, unsigned size)
{
    CPUState *cs = current_cpu;

    if (!cs) {
        fprintf(stderr, "pvc03v.nand: %s off=%#x size=%u val=%#x (no cpu)\n",
                dir, (int)offset, size, (uint32_t)value);
        return;
    }
    fprintf(stderr, "pvc03v.nand: cpu%d pc=%#x %s%#x size=%u val=%#x\n",
            cs->cpu_index, (uint32_t)ARM_CPU(cs)->env.regs[15],
            dir, (int)offset, size, (uint32_t)value);
}

static uint64_t pvc03v_nand_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t v = 0;
    unsigned i;

    if (offset + size > 0x1000) {
        return 0;
    }

    /* The data port streams 512-byte blocks in command order.  Page-start
     * blocks are followed by their spare area, where byte 0 is the 0xC9
     * magic checked by both the boot loader and the RTOS driver's probe
     * (0x6404688 spare-chain search).  Bring-up: the same FIFO serves the
     * boot-loader1 path and the RTOS driver; both issue the 0x78e-class
     * page triggers and 520-byte (512 data + 8 spare) transfers. */
    if (offset == 0x1c || offset == 0x1d) {
        uint8_t *flash = memory_region_get_ram_ptr(&s->nand_flash);

        /* RTOS media-copy spare window: the copy's DMA path (see
         * pvc03v_nand_dma_ipc_write) popped the 512-byte sector from
         * nand_fifo and positioned the port at that quarter's 8-byte
         * user spare; serve it without touching the block ring. */
        if (s->nand_spare_left) {
            for (i = 0; i < size; i++) {
                unsigned pos = 8 - s->nand_spare_left;
                uint32_t p = s->nand_spare_off + pos;
                uint8_t b = 0xff;
                if (p < s->nand_flash_len) {
                    b = flash[p];
                }
                if (pos == 7 && s->nand_spare_mask_b7) {
                    b = 0xff;
                }
                v |= (uint32_t)b << (8 * i);
                s->nand_spare_left--;
            }
            return v;
        }

        /* Bring-up diagnostic: FIFO boundary snapshot on data-port reads
         * taken while no block is being streamed.  Catches which flash
         * bytes the RTOS "spare check" reads (8 bytes after the 0x100
         * trigger at 0x6405b0e) actually come from. */
        if (pvc03v_nand_trace_enabled() && !s->nand_blk_active) {
            CPUState *cs = current_cpu;
            fprintf(stderr,
                    "pvc03v.nfifo: cpu%d pc=%#x RD0x%02x size=%u cnt=%u "
                    "head=%u off=%#x pos=%u meta=%u mpos=%u\n",
                    cs ? cs->cpu_index : -1,
                    cs ? ARM_CPU(cs)->env.regs[15] : 0,
                    (unsigned)offset, size,
                    s->nand_fifo_count, s->nand_fifo_head,
                    s->nand_blk_off, s->nand_blk_pos,
                    s->nand_meta_active, s->nand_meta_pos);
        }

        for (i = 0; i < size; i++) {
            uint8_t b = 0xff;
            if (!s->nand_blk_active) {
                if (s->nand_fifo_count == 0) {
                    v |= (uint32_t)b << (8 * i);
                    continue;
                }
                s->nand_blk_off = s->nand_fifo[s->nand_fifo_head];
                s->nand_fifo_head = (s->nand_fifo_head + 1) % 64;
                s->nand_fifo_count--;
                s->nand_blk_pos = 0;
                s->nand_meta_active = false;
                s->nand_meta_pos = 0;
                s->nand_blk_active = true;
            }
            if (s->nand_meta_active) {
                uint32_t p = s->nand_blk_off + 512 + s->nand_meta_pos;
                /* Out-of-image offsets keep b = 0xff (erased-flash
                 * semantics): our dump never captured the resource
                 * partition rows, and the zero-initialised backing RAM
                 * would otherwise leak 0x00 bytes into reads (which the
                 * RTOS per-sector spare check at 0x6405b32 rejects). */
                if (p < s->nand_flash_len) {
                    b = flash[p];
                }
                /* Real-controller modelling: the die gap after data
                 * blocks 1..3 ends with the block's BCH parity tail,
                 * which the real NAND controller does not expose in the
                 * 520-byte data stream -- on hardware the 8th served
                 * spare byte of those blocks reads 0xff.  The RTOS fn2
                 * page validator (0x6403bca, called via fn_B 0x6403e34
                 * from the probe's 0x6404688) requires exactly that
                 * (buffer[chunk + 519] == 0xff), and the real camera
                 * boots with the same die bytes we serve here, so the
                 * parity tail must be filtered.  Block 0's gap is the
                 * 8-byte user-spare area carrying the 0xC9/0xBB boot
                 * chain, which does pass through unfiltered. */
                if (s->nand_meta_pos == 7 &&
                    s->nand_blk_off % PVC03V_NAND_PAGE_SIZE != 0) {
                    b = 0xff;
                }
                s->nand_meta_pos++;
                if (s->nand_meta_pos >= 8) {
                    pvc03v_nand_end_block(s);
                }
            } else {
                if (s->nand_blk_off + s->nand_blk_pos < s->nand_flash_len) {
                    b = flash[s->nand_blk_off + s->nand_blk_pos];
                }
                s->nand_blk_pos++;
                if (s->nand_blk_pos >= 512) {
                    s->nand_meta_active = true;
                    s->nand_meta_pos = 0;
                }
            }
            v |= (uint32_t)b << (8 * i);
        }
        return v;
    }

    for (i = 0; i < size; i++) {
        hwaddr a = offset + i;
        uint8_t b;
        switch (a) {
        case 0x04: case 0x05:
            b = 0;              /* command/trigger: always complete */
            break;
        case 0x06:
            /* Ready (bit0, as before) plus the driver-armed status bits.
             * Real-controller modelling: the RTOS scan (0x6404d90 block
             * walk) arms [0x6] |= 0x10 before each quarter read and reads
             * it back afterwards as that quarter's data-valid flag
             * (0x6404f20 collects [0x6] & 0x10).  A hardcoded 1 discards
             * the arm and the scan judges every quarter invalid, so no
             * page ever enters the logical->physical offset table.  Bit0
             * stays set for the boot chain's "ready" probes. */
            b = s->nand_regs[0x06] | 1;
            break;
        case 0x07:
            b = 0;
            break;
        case 0x22:
            b = 0x0f;           /* R/B#: ready + all status bits */
            break;
        case 0x23:
            b = 0;
            break;
        case 0x40: case 0x41:
        case 0x42: case 0x43:
            b = 0;              /* ready, no error */
            break;
        case 0x6c:
            b = 1;              /* capability: channel 1 */
            break;
        case 0x6d:
            b = 0;
            break;
        default:
            b = s->nand_regs[a];
            break;
        }
        v |= (uint32_t)b << (8 * i);
    }
    if (pvc03v_nand_trace_enabled() && offset != 0x1c && offset != 0x1d) {
        pvc03v_nand_trace("R", offset, v, size);
    }
    return v;
}

static void pvc03v_nand_write(void *opaque, hwaddr offset,
                              uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    unsigned i;

    if (pvc03v_nand_trace_enabled() && offset != 0x1c && offset != 0x1d) {
        pvc03v_nand_trace("W", offset, value, size);
    }

    if (offset + size > 0x1000) {
        return;
    }

    /* Program data port: accumulate 512+spare chunks until finalize/status. */
    if (offset == 0x1c || offset == 0x1d) {
        if (!s->nand_wr_active) {
            pvc03v_nand_wr_reset(s);
            s->nand_wr_active = true;
        }
        for (i = 0; i < size; i++) {
            uint8_t b = (value >> (8 * i)) & 0xff;
            if (s->nand_wr_pos < sizeof(s->nand_wr_buf)) {
                s->nand_wr_buf[s->nand_wr_pos++] = b;
            }
        }
        return;
    }

    if (offset == 0x04 || offset == 0x05) {
        uint32_t cmd = value & 0xffff;

        /* Bring-up shim (see pvc03v_reset): the RTOS driver's read-ID
         * trigger latches the fabricated chip ID at +0x08; 0x8002 is
         * READ STATUS (bit 0 = 0 pass, bit 6/7 ready + write-enabled). */
        if (cmd == 0x8006) {
            s->nand_regs[0x08] = s->nand_id & 0xff;
            s->nand_regs[0x09] = (s->nand_id >> 8) & 0xff;
        } else if (cmd == 0x8002) {
            if (s->nand_wr_active || s->nand_wr_pos) {
                pvc03v_nand_commit_page(s);
                pvc03v_nand_wr_reset(s);
            }
            s->nand_regs[0x08] = 0xc0 | (s->nand_status_fail ? 1 : 0);
            s->nand_regs[0x09] = 0x00;
        } else if ((cmd & 0x7800) == 0x7800) {
            /* 0x7830: finalize the four-chunk RMW page write. */
            if (s->nand_wr_active || s->nand_wr_pos) {
                pvc03v_nand_commit_page(s);
                pvc03v_nand_wr_reset(s);
            }
        } else if ((cmd & 0x780e) == 0x680e) {
            /* 0x683e: page-program setup; data follows on +0x1c. */
            if (s->nand_wr_pos == 0) {
                pvc03v_nand_wr_reset(s);
            }
            s->nand_wr_active = true;
        } else if ((cmd & 0x1ce) == 0x182) {
            /* 0x1b2/0x182: block erase (64 pages per block).  Mask bits 1..8
             * so read triggers such as 0x3be cannot match. */
            if (pvc03v_nand_trace_enabled() ||
                getenv("PVC03V_NAND_LOG_ERASE")) {
                fprintf(stderr, "pvc03v.nand: erase cmd=0x%x page=%u\n",
                        cmd, s->nand_addr);
            }
            pvc03v_nand_erase_block(s);
            pvc03v_nand_wr_reset(s);
        }

        /* 0x78e | variant (0x30 on channel 1) queues the quarter selected
         * by +0x12/+0x13 of the page row written to +0x14..+0x16.  0x700
         * queues the next 512-byte quarter inside the same page.
         *
         * All readers (loader1, single-page 0x6403a5c, boot scan 0x6404d90,
         * and media copy 0x640564e) flush the hardware FIFO explicitly via
         * [+0x40] |= 0x10 before starting a new stream; 0x78e itself never
         * flushes the FIFO (the boot scan prefetches 4 non-sequential block
         * heads 64 pages apart in the FIFO). */
        if ((cmd & 0x38e) == 0x38e) {
            /* The early boot loader ORs a spare-learned 0x40 "extra" into
             * +0x14 (plane/read-mode flag, not part of the page index).
             * Once the RTOS exception vector at PA 0x448 is live, +0x14..+0x16
             * holds plain 16-bit/24-bit page rows where bit 6 (0x40) is bit 0
             * of the physical block number and must NOT be stripped. */
            uint32_t vec = 0;
            uint32_t page;
            uint16_t col = s->nand_regs[0x12] |
                           ((uint16_t)s->nand_regs[0x13] << 8);

            address_space_read(&address_space_memory, 0x448,
                               MEMTXATTRS_UNSPECIFIED, &vec, 4);
            page = (s->boot_loader1 && vec != 0x06280000u)
                   ? (s->nand_addr & ~0x40u)
                   : s->nand_addr;
            s->nand_page = page;
            s->nand_block = pvc03v_nand_col_to_block(col);
            pvc03v_nand_fifo_push(s, page * PVC03V_NAND_PAGE_SIZE +
                                     pvc03v_nand_block_offset(s->nand_block));
        } else if (cmd == 0x700) {
            uint32_t off;
            if (s->nand_block < 3) {
                s->nand_block++;
            }
            off = s->nand_page * PVC03V_NAND_PAGE_SIZE +
                  pvc03v_nand_block_offset(s->nand_block);
            pvc03v_nand_fifo_push(s, off);
        }
        return;
    }

    /* Hardware FIFO flush: every reader (loader1 0x3b6, single-page 0x6403a74,
     * boot scan 0x6404d64, media copy 0x64056e6/0x6405720) writes bit 4 (0x10)
     * to +0x40 before starting a new prefetch stream. */
    if (offset <= 0x40 && offset + size > 0x40) {
        uint8_t b40 = (value >> ((0x40 - offset) * 8)) & 0xff;
        if (b40 & 0x10) {
            pvc03v_nand_fifo_clear(s);
        }
    }

    if (offset == 0x14 || offset == 0x15) {
        pvc03v_nand_wr_reset(s);
        if (size == 1) {
            unsigned shift = (offset - 0x14) * 8;
            s->nand_addr = (s->nand_addr & ~(0xffu << shift)) |
                           ((value & 0xff) << shift);
        } else {
            s->nand_addr = (s->nand_addr & 0xffff0000u) |
                           (value & 0xffff);
        }
        return;
    }
    if (offset == 0x16) {
        pvc03v_nand_wr_reset(s);
        s->nand_addr = (s->nand_addr & 0xffffu) |
                       ((value & 0xff) << 16);
        return;
    }

    for (i = 0; i < size; i++) {
        hwaddr a = offset + i;
        if (a == 0x04 || a == 0x05) {
            continue;           /* command register self-clears */
        }
        s->nand_regs[a] = (value >> (8 * i)) & 0xff;
    }
}

static const MemoryRegionOps pvc03v_nand_ops = {
    .read = pvc03v_nand_read,
    .write = pvc03v_nand_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Coprocessor IPC channel 0 at 0x7F000D00 (used by RTOS NAND sector DMA
 * 0x640c2ea -> 0x65b3bac -> 0x6576eac).
 *
 * For each 512-byte sector in the RTOS media-copy pipeline (0x6405b6a),
 * 0x640c2ea writes the target RAM address into the 64-byte shadow block
 * at [0x06F165EC] (+0x0e low16, +0x10 high16) and sends a 6-byte IPC
 * command (header 0x02a00600 at +0x08, shadow pointer at +0x0c, trigger
 * write at +0x04).  The hardware pops the oldest 512-byte chunk from the
 * NAND controller FIFO into that destination and leaves its 8-byte user
 * spare at the NAND data port (+0x1c) for 0x6405b12..26 to validate.
 */
static uint64_t pvc03v_nand_dma_ipc_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    PVC03VState *s = opaque;
    unsigned idx = offset >> 2;

    return idx < 4 ? s->nand_dma_ipc_regs[idx] : 0;
}

static void pvc03v_nand_dma_ipc_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    unsigned idx = offset >> 2;

    if (idx < 4) {
        s->nand_dma_ipc_regs[idx] = value;
    }
    if (offset == 0x04 &&
        (s->nand_dma_ipc_regs[2] & 0xffff0000u) == 0x02a00000u) {
        uint32_t desc = s->nand_dma_ipc_regs[3];
        uint16_t dst_lo = 0, dst_hi = 0;
        uint32_t copy_dest;
        uint32_t off = PVC03V_NAND_FLASH_SIZE;
        uint8_t data[512];

        address_space_read(&address_space_memory,
                           (desc | 0x80000000u) + 14,
                           MEMTXATTRS_UNSPECIFIED, &dst_lo, 2);
        address_space_read(&address_space_memory,
                           (desc | 0x80000000u) + 16,
                           MEMTXATTRS_UNSPECIFIED, &dst_hi, 2);
        copy_dest = (uint32_t)dst_lo | ((uint32_t)dst_hi << 16);

        pvc03v_nand_end_block(s);
        if (s->nand_fifo_count > 0) {
            off = s->nand_fifo[s->nand_fifo_head];
            s->nand_fifo_head = (s->nand_fifo_head + 1) % 64;
            s->nand_fifo_count--;
        }
        memset(data, 0xff, sizeof(data));
        if (off + 512 <= s->nand_flash_len) {
            uint8_t *flash = memory_region_get_ram_ptr(&s->nand_flash);
            memcpy(data, flash + off, 512);
        }
        address_space_write(&address_space_memory,
                            copy_dest | 0x80000000u,
                            MEMTXATTRS_UNSPECIFIED, data, 512);
        s->nand_spare_off = off + 512;
        s->nand_spare_mask_b7 = (off % PVC03V_NAND_PAGE_SIZE) != 0;
        s->nand_spare_left = 8;
        if (pvc03v_nand_trace_enabled()) {
            fprintf(stderr,
                    "pvc03v.nand: DMA off=%#x (page=%u) -> dest=%#x cnt=%u\n",
                    off, off / PVC03V_NAND_PAGE_SIZE, copy_dest,
                    s->nand_fifo_count);
        }
    }
}

static const MemoryRegionOps pvc03v_nand_dma_ipc_ops = {
    .read = pvc03v_nand_dma_ipc_read,
    .write = pvc03v_nand_dma_ipc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Power-lever GPIO input pad at 0x7F081000.
 *
 * image3's pinmux table writes 0x77010010 to 0x7F081000 (pad mux/pull
 * config), while the RTOS power-lever reader 0x65007a0 reads the low
 * halfword and computes `1 & ~(val >> 4)` (bit 4 == 0 means power lever
 * ON, bit 4 == 1 means OFF -> immediate shutdown into dram_sleep L=108
 * at 0x63c88a6).  On plain RAM backing, image3's write leaves bit 4 set
 * and causes an immediate power-down after staging.  Report bit 4 clear
 * (power ON) unless PVC03V_POWER_OFF=1 is set.
 */
static uint64_t pvc03v_pwr_gpio_read(void *opaque, hwaddr offset,
                                     unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t v = s->pwr_gpio_reg;
    bool off = (s->ctl_flags & PVC03V_CTL_FLAG_POWER_OFF) != 0;

    if (getenv("PVC03V_POWER_OFF") &&
        strcmp(getenv("PVC03V_POWER_OFF"), "0") != 0) {
        off = true;
    }
    if (off) {
        v |= 0x10u;
    } else {
        v &= ~0x10u;
    }
    return (v >> ((offset & 3) * 8)) & ((1ull << (size * 8)) - 1);
}

static void pvc03v_pwr_gpio_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t mask = (size == 4) ? 0xffffffffu : ((1u << (size * 8)) - 1);
    unsigned shift = (offset & 3) * 8;

    s->pwr_gpio_reg = (s->pwr_gpio_reg & ~(mask << shift)) |
                      (((uint32_t)value & mask) << shift);
}

static const MemoryRegionOps pvc03v_pwr_gpio_ops = {
    .read = pvc03v_pwr_gpio_read,
    .write = pvc03v_pwr_gpio_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Hardware ADC blocks (0x7F030000, 0x7F031000, 0x7F032000) polled by
 * program VA 0x0659ED98 / 0x06544974 for resistor-ladder camera keys,
 * battery voltage, and switches.
 *
 *   Block 0 (0x7F030000, ch 0..11, regs +0x14..+0x40):
 *     ch 1 (+0x18): Left Drive Mode Dial (Single=670, Burst I=490, ...)
 *     ch 5 (+0x28): AF joystick ladder (0x065454d8, thresholds 0/184/387/602/802)
 *                   LEFT=0, UP=184, RIGHT=387, DOWN=602, idle=0x3FF
 *     ch 11 (+0x40): Main battery 10-bit SAR ADC (0..1023)
 *   Block 1 (0x7F031000, ch 20..26, regs +0x14..+0x2C):
 *     ch 1 (+0x18): AF_AE_LOCK / Fn2 ladder (0x06544a84): AF_AE_LOCK=300, idle=0x3FF
 *     ch 4 (+0x24): Right Mode Dial (PASM/iA/C1/C2/C3/S&Q/Video)
 *     ch 6 (+0x2C): DISP / DELETE(BACK) 3-pos ladder (0x0654492c): neutral=0x200
 *   Block 2 (0x7F032000, ch 27..30, regs +0x14..+0x20):
 *     ch 0 (+0x14): Rear D-pad / MENU-SET ladder (0x06545554): idle=0x3FF
 *     ch 3 (+0x20): Aux battery/temp monitor: 0x3FF
 *
 * Also mirrors sub-MCU SPI key bits (PLAY = bit 12, SHUTTER_HALF = bit 13,
 * active-low) into the RAM cache 0x08AA0974+2 populated by 0x06549df8 right
 * before Block 0 conversion starts.
 */
static uint64_t pvc03v_adc_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VAdcCtx *ctx = opaque;
    PVC03VState *s = ctx->s;
    uint32_t v = 0;

    if (offset == 0x00 || offset == 0x58) {
        return 0; /* conversion never busy */
    }
    if (offset >= 0x14 && offset <= 0x40 && ((offset - 0x14) & 3) == 0) {
        unsigned ch = (offset - 0x14) >> 2;
        v = 0;
        if (ctx->block == 0 && ch == 1) {
            /* Left Drive Mode Dial (real S5 hardware calibrated:
             * Single=670, Burst I=490, Burst II=319, Time Lapse=160,
             * Self-Timer=0). */
            v = s->ctl_drive_dial;
        } else if (ctx->block == 1 && ch == 4) {
            /* Right Mode Dial (PASM/iA/C1/C2/C3/S&Q/Video). */
            v = s->ctl_mode_dial;
        } else if (ctx->block == 0 && ch == 5) {
            v = 0x3ffu; /* AF joystick ladder idle */
            if (s->key_state & 0x00010000u) {        /* LEFT */
                v = 0;
            } else if (s->key_state & 0x00020000u) { /* UP */
                v = 184;
            } else if (s->key_state & 0x00040000u) { /* RIGHT */
                v = 387;
            } else if (s->key_state & 0x00080000u) { /* DOWN */
                v = 602;
            }
        } else if (ctx->block == 1 && ch == 1) {
            v = 0x3ffu; /* AF_AE_LOCK / Fn2 ladder idle */
            if (s->key_state & 0x00002000u) {        /* AF_AE_LOCK -> raw 0x4000 */
                v = 300;
            }
        } else if (ctx->block == 1 && ch == 6) {
            v = 0x200u; /* DISP / DELETE(BACK) 3-pos ADC ladder idle (neutral 512) */
            if (s->key_state & 0x00000040u) {        /* DISP        -> raw 0x20000 (<= 341) */
                v = 0;
            } else if (s->key_state & 0x00008000u) { /* DELETE/BACK -> raw 0x10000 (>= 682) */
                v = 850;
            }
        } else if (ctx->block == 2 && ch == 0) {
            v = 0x3ffu; /* Rear D-pad (LEFT / UP / RIGHT / DOWN) ladder idle */
            if (s->key_state & 0x00000002u) {        /* LEFT  -> raw 0x20 -> evt 3 */
                v = 0;
            } else if (s->key_state & 0x00000008u) { /* UP    -> raw 0x04 -> evt 5 */
                v = 184;
            } else if (s->key_state & 0x00000010u) { /* RIGHT -> raw 0x10 -> evt 4 */
                v = 387;
            } else if (s->key_state & 0x00000001u) { /* DOWN  -> raw 0x08 -> evt 6 */
                v = 602;
            }
        } else if (ctx->block == 0 && ch == 11) {
            v = s->ctl_battery; /* main battery voltage */
        } else if (ctx->block == 2 && ch == 3) {
            v = s->ctl_aux; /* auxiliary battery/temp monitor */
        }
    }
    return v;
}

static void pvc03v_adc_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    PVC03VAdcCtx *ctx = opaque;
    PVC03VState *s = ctx->s;

    if (ctx->block == 0 && offset == 0x00 && (value & 1u) && s->ram_ptr) {
        /* 0x06544974 calls 0x06549df8 (sub-MCU SPI -> 0x08AA0974) right before
         * starting ADC Block 0.  Idle sub-MCU bytes are 0xFF (all active-low
         * switches released, including bit 8 lock/hold switch and bit 12
         * SHUTTER_FULL / bit 13 WB). */
        uint16_t sub = 0xffffu;
        if (s->key_state & 0x00000800u) { sub &= ~(1u << 12); }
        memcpy(s->ram_ptr + 0x08AA0976u, &sub, 2);
    }
}

static const MemoryRegionOps pvc03v_adc_ops = {
    .read = pvc03v_adc_read,
    .write = pvc03v_adc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void pvc03v_i2c_update(PVC03VI2cCtx *bus)
{
    bool level = (bus->regs[0] & 0x30u) == 0x30u;

    if (level != bus->irq_level) {
        if (level) {
            bus->irq_assertions++;
        } else {
            bus->irq_clears++;
        }
        bus->irq_level = level;
    }
    qemu_set_irq(bus->irq, level);
}

static uint64_t pvc03v_i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VI2cCtx *bus = opaque;
    uint32_t v = 0;

    bus->reads++;
    if ((offset & 3u) == 0u && offset <= 0x10u) {
        v = bus->regs[offset >> 2];
    } else {
        static bool warned[PVC03V_I2C_COUNT];
        if (!warned[bus->index]) {
            warned[bus->index] = true;
            fprintf(stderr, "pvc03v.i2c[%d]: unsupported read offset=0x%03"
                    HWADDR_PRIx "\n", bus->index, offset);
        }
    }
    if (getenv("PVC03V_I2C_TRACE")) {
        fprintf(stderr, "pvc03v.i2c[%d] read  +0x%03" HWADDR_PRIx
                " = 0x%08x\n", bus->index, offset, v);
    }
    return v;
}

static void pvc03v_i2c_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    PVC03VI2cCtx *bus = opaque;

    bus->writes++;
    if ((offset & 3u) != 0u || offset > 0x10u) {
        fprintf(stderr, "pvc03v.i2c[%d]: unsupported write offset=0x%03"
                HWADDR_PRIx " value=0x%08x\n", bus->index, offset,
                (unsigned)value);
        return;
    }
    if (offset == 0) {
        /* Hardware owns pending; firmware clears it by writing bit 4 low.
         * Keep the other observed control bits, including bit 8. */
        uint32_t pending = bus->regs[0] & (uint32_t)value & 0x10u;
        bus->regs[0] = ((uint32_t)value & ~0x10u) | pending;
    } else {
        bus->regs[offset >> 2] = (uint32_t)value;
    }
    if (offset == 4 && (((value & 0xf0u) == 0xf0u) ||
                        ((value & 0xf0u) == 0xb0u))) {
        bus->starts++;
        if (getenv("PVC03V_I2C_NO_ERROR") == NULL ||
            strcmp(getenv("PVC03V_I2C_NO_ERROR"), "0") == 0) {
            bus->regs[1] |= 0x08u;
            bus->regs[0] |= 0x10u;
            bus->errors++;
        }
        if (getenv("PVC03V_I2C_TRACE") && bus->starts <= 64) {
            fprintf(stderr,
                    "pvc03v.i2c[%d]: START data=0x%08x status=0x%08x "
                    "control=0x%08x profile=%s\n", bus->index, bus->regs[3],
                    bus->regs[1], bus->regs[0],
                    (getenv("PVC03V_I2C_NO_ERROR") &&
                     strcmp(getenv("PVC03V_I2C_NO_ERROR"), "0") != 0) ?
                    "no-completion" : "generic-controller-error");
        }
    }
    if (getenv("PVC03V_I2C_TRACE")) {
        fprintf(stderr, "pvc03v.i2c[%d] write +0x%03" HWADDR_PRIx
                " <- 0x%08x (ctrl=0x%08x status=0x%08x)\n",
                bus->index, offset, (unsigned)value, bus->regs[0],
                bus->regs[1]);
    }
    pvc03v_i2c_update(bus);
}

static const MemoryRegionOps pvc03v_i2c_ops = {
    .read = pvc03v_i2c_read,
    .write = pvc03v_i2c_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* GPIO button input pads (bit 4 active-low by default, or active-high). */
static uint64_t pvc03v_btn_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VBtnGpioCtx *ctx = opaque;
    PVC03VState *s = ctx->s;
    uint8_t *pr = memory_region_get_ram_ptr(&s->periph);
    uint32_t v = 0;
    bool pressed = (ctx->key_mask != 0) && ((s->key_state & ctx->key_mask) != 0);

    if (s->key_trace && pressed != ctx->last_pressed) {
        fprintf(stderr, "[key] gpio 0x%08" HWADDR_PRIx
                " mask=0x%x pressed=%d (guest read)\n",
                ctx->addr, ctx->key_mask, pressed);
        ctx->last_pressed = pressed;
    }

    memcpy(&v, pr + (ctx->addr - PVC03V_PERIPH_BASE), 4);
    if (ctx->active_high ? pressed : !pressed) {
        v |= 0x10u;
    } else {
        v &= ~0x10u;
    }
    return (v >> ((offset & 3) * 8)) & ((1ull << (size * 8)) - 1);
}

static void pvc03v_btn_gpio_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    PVC03VBtnGpioCtx *ctx = opaque;
    PVC03VState *s = ctx->s;
    uint8_t *pr = memory_region_get_ram_ptr(&s->periph);
    uint32_t v = 0;
    uint32_t mask = (size == 4) ? 0xffffffffu : ((1u << (size * 8)) - 1);
    unsigned shift = (offset & 3) * 8;

    memcpy(&v, pr + (ctx->addr - PVC03V_PERIPH_BASE), 4);
    v = (v & ~(mask << shift)) | (((uint32_t)value & mask) << shift);
    memcpy(pr + (ctx->addr - PVC03V_PERIPH_BASE), &v, 4);
}

static const MemoryRegionOps pvc03v_btn_gpio_ops = {
    .read = pvc03v_btn_gpio_read,
    .write = pvc03v_btn_gpio_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Media DSP boot handshake at 0x7B004000..0x7B004014.
 *
 * After Stage 0 (postboot1), 0x65493c0 loads the auxiliary media DSP's
 * data/code into 0x7B000000..0x7B030000, writes 0x156013ff to
 * 0x7C14074C to release the DSP from reset, and then 0x65491ee spins on
 * [0x7B004000] != 0 before checking shared-RAM magic words (0x1234,
 * 0x5678, 0x9012, 0x3456, 0x7890) at p0/p1 and [0x7B004008] != 0.
 * Since the proprietary media DSP core is not modelled, populate its
 * handshake header and canary words in unused media_ram (0x7B030000+)
 * once 0x7C14074C holds 0x156013ff.  PVC03V_DSP_HS_STUB=0 disables.
 */
static uint64_t pvc03v_media_dsp_hs_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *mr = memory_region_get_ram_ptr(&s->media_ram);
    uint8_t *sc = memory_region_get_ram_ptr(&s->sysctl);
    uint32_t boot_magic = 0, ready = 0, v = 0;

    memcpy(&boot_magic, sc + 0x14074c, 4);
    memcpy(&ready, mr + 0x4000, 4);
    if (boot_magic == 0x156013ffu && ready == 0) {
        uint32_t one = 1;
        uint32_t off0 = 0x40000u; /* -> 0x7B080000 */
        uint32_t off1 = 0x40800u; /* -> 0x7B081000 */
        uint16_t m1234_16 = 0x1234u;
        uint32_t m1234 = 0x1234u, m5678 = 0x5678u;
        uint32_t m9012 = 0x9012u, m3456 = 0x3456u, m7890 = 0x7890u;

        memcpy(mr + 0x80000 + 0x0068, &m1234_16, 2);
        memcpy(mr + 0x81000 + 0x0160, &m1234, 4);
        memcpy(mr + 0x81000 + 0x3208, &m5678, 4);
        memcpy(mr + 0x81000 + 0x40e8, &m9012, 4);
        memcpy(mr + 0x81000 + 0x4370, &m3456, 4);
        memcpy(mr + 0x81000 + 0x4524, &m7890, 4);
        memcpy(mr + 0x81000 + 0x79f0, &m5678, 4);

        memcpy(mr + 0x4000, &one, 4);
        memcpy(mr + 0x4008, &one, 4);
        memcpy(mr + 0x400c, &off0, 4);
        memcpy(mr + 0x4010, &off1, 4);
    }
    memcpy(&v, mr + 0x4000 + offset, size);
    return v;
}

static void pvc03v_media_dsp_hs_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *mr = memory_region_get_ram_ptr(&s->media_ram);

    memcpy(mr + 0x4000 + offset, &value, size);
}

static const MemoryRegionOps pvc03v_media_dsp_hs_ops = {
    .read = pvc03v_media_dsp_hs_read,
    .write = pvc03v_media_dsp_hs_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Media DSP #1 boot handshake at 0x7B044200..0x7B044208 (0x64ab574).
 *
 * After DSP #0 completes, 0x64ab56e loads DSP #1 into 0x7B040000..0x7B070000
 * and polls [0x7B044200] != 0 for the shared-block halfword offset relative
 * to 0x7B040000.  Point it to unused scratch at 0x7B090000 (off = 0x28000).
 */
static uint64_t pvc03v_media_dsp1_hs_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *mr = memory_region_get_ram_ptr(&s->media_ram);
    uint32_t ready = 0, v = 0;

    memcpy(&ready, mr + 0x44200, 4);
    if (ready == 0) {
        uint32_t off = 0x28000u; /* -> 0x7B040000 + (0x28000 << 1) = 0x7B090000 */
        memcpy(mr + 0x44200, &off, 4);
    }
    memcpy(&v, mr + 0x44200 + offset, size);
    return v;
}

static void pvc03v_media_dsp1_hs_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *mr = memory_region_get_ram_ptr(&s->media_ram);

    memcpy(mr + 0x44200 + offset, &value, size);
}

static const MemoryRegionOps pvc03v_media_dsp1_hs_ops = {
    .read = pvc03v_media_dsp1_hs_read,
    .write = pvc03v_media_dsp1_hs_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- Audio DMA capture ---------------------------------------------------
 * The AVIO layer programs DMA channel 1 through the sysctl window.  The
 * registers at 0x7C140618 (source PA) and 0x7C14061c (byte length) are
 * written for every PCM burst; the overlay below mirrors all accesses back
 * into the original sysctl RAM and, when PVC03V_AUDIO_CAPTURE is set, copies
 * the source buffer out as a 48 kHz mono s16le WAV (matching SP804 Timer #3
 * 0x064C034A 0x44AA2 @ 27 MHz = 10.4167 ms / 500 samples). */
static void pvc03v_audio_put16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
}

static void pvc03v_audio_put32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = (v >> 24) & 0xff;
}

static void pvc03v_audio_capture(PVC03VState *s)
{
    uint32_t len = s->audio_len & ~1u;
    uint8_t *buf, hdr[44];
    char *name;
    FILE *f;
    MemTxResult res;
    uint32_t i, nonzero = 0;

    if (!s->audio_path || s->audio_src == 0 || len < 2 ||
        len > PVC03V_AUDIO_MAX_BYTES) {
        if (s->audio_trace) {
            error_report("pvc03v.audio: skip capture src=%#x len=%u",
                         s->audio_src, s->audio_len);
        }
        return;
    }
    if (s->audio_captures >= 32) {
        return;
    }

    name = s->audio_captures == 0 ? g_strdup(s->audio_path) :
           g_strdup_printf("%s.%02d", s->audio_path, s->audio_captures);
    buf = g_malloc(len);
    res = address_space_read(&address_space_memory, s->audio_src,
                             MEMTXATTRS_UNSPECIFIED, buf, len);
    if (res != MEMTX_OK) {
        error_report("pvc03v.audio: read failed src=%#x len=%u",
                     s->audio_src, len);
        g_free(buf);
        g_free(name);
        return;
    }
    for (i = 0; i + 1 < len; i += 2) {
        if (buf[i] || buf[i + 1]) {
            nonzero++;
        }
    }

    memcpy(hdr, "RIFF", 4);
    pvc03v_audio_put32(hdr + 4, 36 + len);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    pvc03v_audio_put32(hdr + 16, 16);
    pvc03v_audio_put16(hdr + 20, 1);       /* PCM */
    pvc03v_audio_put16(hdr + 22, 1);       /* mono */
    pvc03v_audio_put32(hdr + 24, 48000);
    pvc03v_audio_put32(hdr + 28, 48000 * 2);
    pvc03v_audio_put16(hdr + 32, 2);
    pvc03v_audio_put16(hdr + 34, 16);
    memcpy(hdr + 36, "data", 4);
    pvc03v_audio_put32(hdr + 40, len);

    f = fopen(name, "wb");
    if (!f) {
        error_report("pvc03v.audio: cannot open %s", name);
        g_free(buf);
        g_free(name);
        return;
    }
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(buf, 1, len, f);
    fclose(f);
    error_report("pvc03v.audio: captured %s src=%#x bytes=%u nonzero=%u",
                 name, s->audio_src, len, nonzero);
    s->audio_captures++;
    g_free(buf);
    g_free(name);
}

static uint64_t pvc03v_audio_cap_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->sysctl) +
                 (PVC03V_AUDIO_BASE - PVC03V_SYSCTL_BASE);
    uint64_t v = 0;
    unsigned i;

    if (offset + size > PVC03V_AUDIO_SIZE) {
        return 0;
    }
    for (i = 0; i < size; i++) {
        v |= (uint64_t)p[offset + i] << (8 * i);
    }
    return v;
}

static void pvc03v_audio_cap_write(void *opaque, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->sysctl) +
                 (PVC03V_AUDIO_BASE - PVC03V_SYSCTL_BASE);
    unsigned i;

    if (offset + size > PVC03V_AUDIO_SIZE) {
        return;
    }
    for (i = 0; i < size; i++) {
        p[offset + i] = (value >> (8 * i)) & 0xff;
    }
    if (s->audio_trace) {
        error_report("pvc03v.audio: write +%#x = %#x size=%u",
                     (unsigned)offset, (unsigned)value, size);
    }
    if (offset == 0x18) {
        s->audio_src = value;
    } else if (offset == 0x1c) {
        s->audio_len = value;
        pvc03v_audio_capture(s);
    }
}

static const MemoryRegionOps pvc03v_audio_cap_ops = {
    .read = pvc03v_audio_cap_read,
    .write = pvc03v_audio_cap_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* Boot window selector: loader1 writes 0x102 to map the low VA window onto
 * SRAM+0x28000 (loader2 header), loader2 writes 0x104 to map it back to the
 * low RAM buffer that receives image3. */
static uint64_t pvc03v_bootwin_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;
    return s->bootwin_code;
}

static void pvc03v_bootwin_write(void *opaque, hwaddr offset,
                                 uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t code = value & 0xfff;

    if (code == 0x102) {
        memory_region_set_enabled(&s->sram_window, true);
        memory_region_set_enabled(&s->low_ram, false);
        s->bootwin_code = 0x102;
    } else if (code == 0x104) {
        memory_region_set_enabled(&s->sram_window, false);
        memory_region_set_enabled(&s->low_ram, true);
        s->bootwin_code = 0x104;
    }
}

static const MemoryRegionOps pvc03v_bootwin_ops = {
    .read = pvc03v_bootwin_read,
    .write = pvc03v_bootwin_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* DDR init handshake at 0x7c015210: loader2 writes 0x101100ef to
 * 0x7c015010, then spins until the low byte reads back 0xef and later
 * waits for bit 7.  The register is read-only from the firmware's point
 * of view, so report success unconditionally. */
static uint64_t pvc03v_ddr_read(void *opaque, hwaddr offset, unsigned size)
{
    return 0xef;
}

static void pvc03v_ddr_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    if ((value & 0xffff) == 0x00ef || (value & 0xff) == 0xef) {
        s->ddr_handshake = 0xef;
    } else {
        s->ddr_handshake = value & 0xffffffffu;
    }
}

static const MemoryRegionOps pvc03v_ddr_ops = {
    .read = pvc03v_ddr_read,
    .write = pvc03v_ddr_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* DDR PHY window used by the loader2 body.  The body writes PHY
 * configuration words and then polls bit 3 of offset 0x170 until the
 * PHY reports ready.  A small register file with a permanently-ready
 * status bit is enough for bring-up. */
static void pvc03v_ddr_phy_write(void *opaque, hwaddr offset,
                                 uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;

    if (offset + size <= PVC03V_DDR_PHY_SIZE) {
        s->ddr_phy_regs[offset >> 2] = value;
    }
}

static uint64_t pvc03v_ddr_phy_read_status(void *opaque, hwaddr offset,
                                           unsigned size)
{
    PVC03VState *s = opaque;

    if (offset == 0x170) {
        return s->ddr_phy_regs[offset >> 2] | 8u;
    }
    if (offset >= PVC03V_DDR_PHY_SIZE) {
        return 0;
    }
    return s->ddr_phy_regs[offset >> 2];
}

static const MemoryRegionOps pvc03v_ddr_phy_ops = {
    .read = pvc03v_ddr_phy_read_status,
    .write = pvc03v_ddr_phy_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ */
/* System controller at 0x7F038000                                     */
/* ------------------------------------------------------------------ */

/* Debug aid (PVC03V_SYSCON_TRACE=1): log every register access with the
 * PC of the accessing instruction.  Brings-up only, off by default. */
static bool pvc03v_syscon_trace_enabled(void)
{
    static int cached = -1;

    if (cached < 0) {
        cached = getenv("PVC03V_SYSCON_TRACE") != NULL;
    }
    return cached;
}

static void pvc03v_syscon_trace(const char *dir, hwaddr offset,
                                uint64_t value, unsigned size)
{
    CPUState *cs = current_cpu;

    if (!cs) {
        fprintf(stderr, "pvc03v.syscon: %s off=%#x size=%u val=%#x (no cpu)\n",
                dir, (int)offset, size, (uint32_t)value);
        return;
    }
    fprintf(stderr, "pvc03v.syscon: cpu%d pc=%#x %s%#x size=%u val=%#x\n",
            cs->cpu_index, (uint32_t)ARM_CPU(cs)->env.regs[15],
            dir, (int)offset, size, (uint32_t)value);
}

static uint64_t pvc03v_syscon_read(void *opaque, hwaddr offset,
                                   unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t v;

    switch (offset) {
    case 0x78:      /* version/config, per Linux pvc_init_early */
        v = 0xf;
        break;
    case 0x7c:
        v = 3;
        break;
    case 0x32c:     /* PLL/clock status: bit 9 = ready */
        v = s->syscon_regs[offset / 4] | 0x200;
        break;
    default:
        v = s->syscon_regs[offset / 4];
        break;
    }
    if (pvc03v_syscon_trace_enabled()) {
        pvc03v_syscon_trace("r", offset, v, size);
    }
    return v;
}

static void pvc03v_syscon_write(void *opaque, hwaddr offset,
                                uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    int idx = offset / 4;

    if (pvc03v_syscon_trace_enabled()) {
        pvc03v_syscon_trace("w", offset, value, size);
    }
    if (idx >= ARRAY_SIZE(s->syscon_regs)) {
        return;
    }
    if (size == 4) {
        s->syscon_regs[idx] = value;
    } else {
        uint32_t mask = (1ull << (size * 8)) - 1;
        int shift = (offset & 3) * 8;
        s->syscon_regs[idx] = (s->syscon_regs[idx] & ~(mask << shift)) |
                              (((uint32_t)value & mask) << shift);
    }
}

static const MemoryRegionOps pvc03v_syscon_ops = {
    .read = pvc03v_syscon_read,
    .write = pvc03v_syscon_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ */
/* OSD scanout and virtual key controller                              */
/* ------------------------------------------------------------------ */

/*
 * Virtual control panel.  Emulator-only debug surface outside every
 * firmware-accessed window so enabling it cannot perturb the boot chain.
 */
static uint64_t pvc03v_ctl_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t v;

    switch (offset & ~3u) {
    case PVC03V_CTL_DRIVE:   v = s->ctl_drive_dial; break;
    case PVC03V_CTL_MODE:    v = s->ctl_mode_dial; break;
    case PVC03V_CTL_BATTERY: v = s->ctl_battery; break;
    case PVC03V_CTL_AUX:     v = s->ctl_aux; break;
    case PVC03V_CTL_FLAGS:   v = s->ctl_flags; break;
    default:                 v = 0; break;
    }
    return (v >> ((offset & 3) * 8)) & ((1ull << (size * 8)) - 1);
}

static void pvc03v_ctl_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;
    uint32_t mask = (size == 4) ? 0xffffffffu : ((1u << (size * 8)) - 1);
    unsigned shift = (offset & 3) * 8;
    uint32_t *reg;

    switch (offset & ~3u) {
    case PVC03V_CTL_DRIVE:   reg = &s->ctl_drive_dial; break;
    case PVC03V_CTL_MODE:    reg = &s->ctl_mode_dial; break;
    case PVC03V_CTL_BATTERY: reg = &s->ctl_battery; break;
    case PVC03V_CTL_AUX:     reg = &s->ctl_aux; break;
    case PVC03V_CTL_FLAGS:   reg = &s->ctl_flags; break;
    default:
        return;
    }
    *reg = (*reg & ~(mask << shift)) | (((uint32_t)value & mask) << shift);
    if ((offset & ~3u) == PVC03V_CTL_FLAGS) {
        fprintf(stderr, "pvc03v.ctl: flags=0x%x (power_off=%d)\n",
                s->ctl_flags,
                !!(s->ctl_flags & PVC03V_CTL_FLAG_POWER_OFF));
    }
}

static const MemoryRegionOps pvc03v_ctl_ops = {
    .read = pvc03v_ctl_read,
    .write = pvc03v_ctl_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint32_t pvc03v_key_bit(QKeyCode q)
{
    switch (q) {
    case Q_KEY_CODE_UP:      return 0x00000008; /* KEY_UP */
    case Q_KEY_CODE_DOWN:    return 0x00000001; /* DOWN */
    case Q_KEY_CODE_LEFT:    return 0x00000002; /* LEFT */
    case Q_KEY_CODE_RIGHT:   return 0x00000010; /* RIGHT */
    case Q_KEY_CODE_RET:
    case Q_KEY_CODE_KP_ENTER: return 0x00000020; /* CENTER */
    case Q_KEY_CODE_ESC:     return 0x00004000; /* Q_MENU */
    case Q_KEY_CODE_SPC:     return 0x00000800; /* SHUTTER_FULL (legacy bit) */
    case Q_KEY_CODE_TAB:     return 0x00000400; /* AF-ON (0x7F080420 active-low) */
    case Q_KEY_CODE_A:       return 0x00000200; /* SHUTTER_FULL (0x7F081038 active-low) */
    case Q_KEY_CODE_D:       return 0x00000080; /* PLAY (0x7F080050 active-low) */
    case Q_KEY_CODE_P:       return 0x00000040; /* DISP (ADC Block 1 ch6 <= 341) */
    case Q_KEY_CODE_F:       return 0x00002000; /* AF_AE_LOCK */
    case Q_KEY_CODE_BACKSPACE:
    case Q_KEY_CODE_DELETE:  return 0x00000100; /* SHUTTER_HALF (0x7F08103C active-high) */
    case Q_KEY_CODE_E:       return 0x00008000; /* DELETE/BACK (ADC Block 1 ch6 >= 682) */
    case Q_KEY_CODE_I:       return 0x01000000; /* ISO */
    case Q_KEY_CODE_F1:      return 0x00100000; /* Fn1 */
    case Q_KEY_CODE_F5:      return 0x00800000; /* Fn5 */
    /* Numeric keypad acts as the AF joystick (ADC block 0 ch 5). */
    case Q_KEY_CODE_KP_4:    return 0x00010000; /* AF joystick LEFT */
    case Q_KEY_CODE_KP_8:    return 0x00020000; /* AF joystick UP */
    case Q_KEY_CODE_KP_6:    return 0x00040000; /* AF joystick RIGHT */
    case Q_KEY_CODE_KP_2:    return 0x00080000; /* AF joystick DOWN */
    default:                 return 0;
    }
}

static void pvc03v_key_update_irq(PVC03VState *s)
{
    if (!s->key_irq) {
        return;
    }
    if (s->key_latch & s->key_irq_enable) {
        qemu_irq_raise(s->key_irq);
    } else {
        qemu_irq_lower(s->key_irq);
    }
}

static void pvc03v_key_event(DeviceState *dev, QemuConsole *src,
                             InputEvent *evt)
{
    PVC03VState *s = PVC03V_MACHINE(qdev_get_machine());
    InputKeyEvent *ke;
    uint32_t bit;

    if (evt->type != INPUT_EVENT_KIND_KEY || !evt->u.key.data) {
        return;
    }
    ke = evt->u.key.data;
    if (!ke->key || ke->key->type != KEY_VALUE_KIND_QCODE) {
        return;
    }
    bit = pvc03v_key_bit(ke->key->u.qcode.data);
    if (!bit) {
        return;
    }
    if (ke->down) {
        s->key_state |= bit;
        s->key_latch |= bit;
    } else {
        s->key_state &= ~bit;
    }
    if (s->key_trace) {
        fprintf(stderr, "[key] event bit=0x%x down=%d state=0x%x latch=0x%x\n",
                bit, ke->down, s->key_state, s->key_latch);
    }
    pvc03v_key_update_irq(s);
}

static const QemuInputHandler pvc03v_key_handler = {
    .name = "pvc03v-key",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = pvc03v_key_event,
};

static uint64_t pvc03v_key_read(void *opaque, hwaddr offset, unsigned size)
{
    PVC03VState *s = opaque;

    switch (offset) {
    case 0x00:
        return s->key_state;
    case 0x04:
        return s->key_latch;
    case 0x08:
        return s->key_irq_enable;
    case 0x0c:
        return s->key_latch & s->key_irq_enable;
    default:
        return 0;
    }
}

static void pvc03v_key_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    PVC03VState *s = opaque;

    switch (offset) {
    case 0x04:
        s->key_latch &= ~(uint32_t)value;
        break;
    case 0x08:
        s->key_irq_enable = value;
        break;
    case 0x0c:
        s->key_latch &= ~(uint32_t)value;
        break;
    default:
        return;
    }
    pvc03v_key_update_irq(s);
}

static const MemoryRegionOps pvc03v_key_ops = {
    .read = pvc03v_key_read,
    .write = pvc03v_key_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* Emulator-only Live View test pattern.  The DMP background alpha=0 is
 * replaced with SMPTE-style bars (plus a bottom grayscale ramp), useful for
 * UI/layout work until a real sensor/IPU stream exists. */
static void pvc03v_liveview_pixel(int x, int y, int w, int h,
                                  uint8_t *r, uint8_t *g, uint8_t *b)
{
    static const uint8_t bars[8][3] = {
        { 235, 235, 235 }, { 235, 235,  16 }, {  16, 235, 235 },
        {  16, 235,  16 }, { 235,  16, 235 }, { 235,  16,  16 },
        {  16,  16, 235 }, {  16,  16,  16 },
    };
    int bar;

    if (y >= (h * 3) / 4) {
        uint8_t v = (uint8_t)((x * 255) / (w > 0 ? w - 1 : 1));
        *r = *g = *b = v;
        return;
    }
    bar = (x * 8) / (w > 0 ? w : 1);
    if (bar < 0) {
        bar = 0;
    } else if (bar > 7) {
        bar = 7;
    }
    *r = bars[bar][0];
    *g = bars[bar][1];
    *b = bars[bar][2];
}

static void pvc03v_osd_refresh(PVC03VState *s)
{
    DisplaySurface *surface;
    uint8_t *dst;
    int stride, w, h, x, y;

    if (!s->osd_con) {
        return;
    }

    /* Normal official UI renders OpenVG into the DMP color buffer (1024x768,
     * active 960x640 3:2 viewport at OpenVG y=128..768, Y-flipped).  Keep
     * Plane A (0x8DC00000, 1024x720) untouched when running PVC03V_OSD_SELFTEST=1
     * or before any DMP frame has been rendered. */
    if (s->dmp_fb_active && s->osd_selftest_phase == 0 && s->ram_ptr &&
        s->dmp_fb_w >= 960 && s->dmp_fb_h >= 640) {
        if (!s->dmp_surface_resized) {
            DisplaySurface *ns = qemu_create_displaysurface(960, 640);
            dpy_gfx_replace_surface(s->osd_con, ns);
            s->dmp_surface_resized = true;
        }
        surface = qemu_console_surface(s->osd_con);
        if (!surface) {
            return;
        }
        dst = surface_data(surface);
        stride = surface_stride(surface);
        w = MIN(surface_width(surface), 960);
        h = MIN(surface_height(surface), 640);
        for (y = 0; y < h; y++) {
            /* Real S5 AVIO scans out DMP DDR top-down (rows 0..639) in
             * 0xRRGGBBAA format (LE bytes [A, B, G, R]), matching Plane A. */
            const uint32_t *src = (const uint32_t *)(s->ram_ptr + s->dmp_fb_pa) +
                                  (size_t)y * s->dmp_fb_w;
            uint32_t *line = (uint32_t *)(dst + y * stride);

            for (x = 0; x < w; x++) {
                uint32_t px = src[x];
                uint8_t r = (px >> 24) & 0xffu;
                uint8_t g = (px >> 16) & 0xffu;
                uint8_t b = (px >> 8) & 0xffu;
                uint8_t a = px & 0xffu;
                uint8_t bg_r = 22, bg_g = 25, bg_b = 30;

                if (s->liveview_pattern) {
                    pvc03v_liveview_pixel(x, y, w, h, &bg_r, &bg_g, &bg_b);
                }
                if (a == 0) {
                    r = bg_r; g = bg_g; b = bg_b;
                } else if (a != 255) {
                    uint8_t inv = 255 - a;
                    r = (r * a + bg_r * inv) / 255;
                    g = (g * a + bg_g * inv) / 255;
                    b = (b * a + bg_b * inv) / 255;
                }
                line[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
        }
        dpy_gfx_update(s->osd_con, 0, 0, w, h);
        return;
    }

    surface = qemu_console_surface(s->osd_con);
    if (!surface) {
        return;
    }
    dst = surface_data(surface);
    stride = surface_stride(surface);
    w = MIN(surface_width(surface), PVC03V_OSD_WIDTH);
    h = MIN(surface_height(surface), 720);

    for (y = 0; y < h; y++) {
        const uint8_t *src = s->osd_ptr + y * PVC03V_OSD_STRIDE;
        uint32_t *line = (uint32_t *)(dst + y * stride);

        for (x = 0; x < w; x++) {
            uint8_t a = src[0];
            uint8_t b = src[1];
            uint8_t g = src[2];
            uint8_t r = src[3];
            uint8_t bg = ((x >> 5) ^ (y >> 5)) & 1 ? 24 : 28;
            uint8_t bg_r = bg, bg_g = bg + 2, bg_b = bg + 4;

            if (s->liveview_pattern) {
                pvc03v_liveview_pixel(x, y, w, h, &bg_r, &bg_g, &bg_b);
            }
            if (a == 0) {
                r = bg_r; g = bg_g; b = bg_b;
            } else if (a != 255) {
                r = (r * a + bg_r * (255 - a)) / 255;
                g = (g * a + bg_g * (255 - a)) / 255;
                b = (b * a + bg_b * (255 - a)) / 255;
            }
            line[x] = (uint32_t)r << 16 | (uint32_t)g << 8 | b;
            src += 4;
        }
    }
    dpy_gfx_update(s->osd_con, 0, 0, w, h);
}

static void pvc03v_osd_timer(void *opaque)
{
    PVC03VState *s = opaque;

    pvc03v_osd_refresh(s);
    timer_mod(s->osd_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
}

/*
 * Bring-up shim (PVC03V_RTOS_TICKLE, default enabled, =0 to disable).
 *
 * The RTOS defers cross-core reschedules when the waking core holds the
 * scheduler lock: it arms the target core's should-run cell and sends SGI-0
 * to every core except itself, expecting the target to consume the
 * handoff at its next interrupt.  On real hardware device interrupts keep
 * flowing at this stage, so the deferred handoff is always consumed.  In
 * this emulator the pre-tick world has no interrupt sources yet (the tick
 * itself is what the handoff would enable), so a core that already idles
 * in WFI never wakes and the handoff starves: the resource-staging thread
 * uiTSK001 stays READY+QUEUED forever.  This timer periodically writes
 * GICD_SGIR (SGI 0, target list = all cores), which is exactly the
 * firmware's own reschedule IPI -- the scheduler's IRQ entry/exit then
 * preempts to the picker and dispatches whatever handoff is pending.
 */
static void pvc03v_sched_tickle(void *opaque)
{
    PVC03VState *s = opaque;
    uint32_t vec = 0;
    uint32_t currents[4] = { 0, 0, 0, 0 };
    uint32_t shouldrun[4] = { 0, 0, 0, 0 };
    uint32_t queues[512];
    int p;
    bool force11c = false;

    /* Gate on the RTOS's own vector install: the IRQ vector at PA 0x18
     * loads its target from PA 0x448, and program.bin's low-RAM vector
     * table stores 0x06280000 there once the RTOS exception entry is
     * live.  A blind heartbeat before that point leaves SGI-0 pending
     * on cores that have not yet installed handlers, and the deferred
     * delivery derails the boot. */
    address_space_read(&address_space_memory, 0x448,
                        MEMTXATTRS_UNSPECIFIED, &vec, 4);
    if (vec != 0x06280000u) {
        goto out;
    }

    address_space_read(&address_space_memory, 0x20040,
                        MEMTXATTRS_UNSPECIFIED, currents, 16);
    address_space_read(&address_space_memory, 0x2004c,
                        MEMTXATTRS_UNSPECIFIED, shouldrun, 16);
    address_space_read(&address_space_memory, 0x200d8,
                        MEMTXATTRS_UNSPECIFIED, queues, sizeof(queues));

    /* Bring-up (PVC03V_TICKLE_11C=1): before worker 0x11c has published
     * 0x090EDB04, restrict early tickles to worker 0x11c so early NAND
     * staging is not disturbed; once 0x090EDB04 is live, scan all 512
     * RTOS priority queues normally across cores 0..2. */
    if (getenv("PVC03V_TICKLE_11C") != NULL &&
        strcmp(getenv("PVC03V_TICKLE_11C"), "0") != 0) {
        uint32_t slot = 0, rpc_base = 0;

        address_space_read(&address_space_memory, 0x090EDB04,
                           MEMTXATTRS_UNSPECIFIED, &rpc_base, 4);
        if (rpc_base != 0x090EDB04u) {
            address_space_read(&address_space_memory, 0x8E15C04,
                               MEMTXATTRS_UNSPECIFIED, &slot, 4);
            memset(queues, 0, sizeof(queues));
            if (slot >= 0x08000000u && slot < 0x0a000000u && (slot & 3) == 0) {
                uint32_t id = 0, entry = 0;

                address_space_read(&address_space_memory, slot + 0xc0,
                                   MEMTXATTRS_UNSPECIFIED, &id, 4);
                address_space_read(&address_space_memory, slot + 0xd8,
                                   MEMTXATTRS_UNSPECIFIED, &entry, 4);
                if ((id & 0xffff) == 0x11cu &&
                    entry >= 0x06280000u && entry < 0x07000000u) {
                    queues[7] = slot;
                    force11c = true;
                }
            }
        }
    }
    for (p = 0; p < 512; p++) {
        uint32_t tcb = queues[p];
        uint32_t word = 0, mark_word = 0, prio = 0xffffffffu, worst = 0;
        bool cell_has_it = false, cur_has_it = false;
        int core = -1, d;

        if (tcb == 0) {
            continue;
        }
        /* Plausibility: a TCB from the firmware's thread heap. */
        if (tcb < 0x08000000u || tcb >= 0x0a000000u || (tcb & 3)) {
            continue;
        }
        /* Only READY threads with a scheduler-saved context (the
         * 0x8000 park mark) can be adopted by the picker. */
        address_space_read(&address_space_memory, tcb + 0x98,
                            MEMTXATTRS_UNSPECIFIED, &mark_word, 4);
        if (pvc03v_nand_trace_enabled() && (mark_word & 0x8000u)) {
            fprintf(stderr, "pvc03v.tickle: p=%d tcb=%#x mark=%#x\n",
                    p, tcb, mark_word);
        }
        if (!(mark_word & 0x8000u)) {
            continue;
        }
        address_space_read(&address_space_memory, tcb + 0xec,
                            MEMTXATTRS_UNSPECIFIED, &word, 4);
        for (d = 0; d < 3; d++) {
            if (shouldrun[d] == tcb) {
                cell_has_it = true;
            }
            if (currents[d] == tcb) {
                cur_has_it = true;
            }
        }
        if (pvc03v_nand_trace_enabled() && (word & 0xff) == 2) {
            fprintf(stderr,
                    "pvc03v.tickle: p=%d tcb=%#x ec=%#x cell=%d cur=%d\n",
                    p, tcb, word, cell_has_it, cur_has_it);
        }
        if ((word & 0xff) != 2 || cur_has_it) {
            continue;
        }

        if (force11c) {
            core = 0;
        } else {
            /* The RTOS runs on cores 0..2 only (core 3 stays in loader3).
             * Low 3 bits of tcb+0x98 are an inverted core-affinity mask:
             * bit d == 0 means core d is eligible to run tcb (0x64780be). */
            for (d = 0; d < 3; d++) {
                uint32_t cprio = 0xffffffffu;
                uint32_t st = 0;

                if (mark_word & (1u << d)) {
                    continue;
                }
                if (currents[d] != 0) {
                    address_space_read(&address_space_memory,
                                       currents[d] + 0xec,
                                       MEMTXATTRS_UNSPECIFIED, &st, 4);
                    if ((st & 0xff) == 0x10u) {
                        core = d;
                        worst = 0xffffffffu;
                        break;
                    }
                    address_space_read(&address_space_memory,
                                       currents[d] + 0x3c,
                                       MEMTXATTRS_UNSPECIFIED,
                                       &cprio, 4);
                    cprio &= 0xff;
                }
                if (cprio >= worst) {
                    worst = cprio;
                    core = d;
                }
            }
        }
        if (core < 0) {
            continue;
        }
        /* Priority sanity: never preempt a better-prio current. */
        address_space_read(&address_space_memory, tcb + 0x3c,
                           MEMTXATTRS_UNSPECIFIED, &prio, 4);
        prio &= 0xff;
        if (pvc03v_nand_trace_enabled()) {
            fprintf(stderr,
                    "pvc03v.tickle: p=%d tcb=%#x core=%d prio=%#x "
                    "worst=%#x -> %s\n",
                    p, tcb, core, prio, worst,
                    (force11c || prio < worst) ? "FIRE" : "skip(prio)");
        }
        if (!force11c && prio >= worst) {
            continue;
        }

        /* The assigner's handoff writes (0x6478148-style bookkeeping
         * plus the 0x6478214 cell copy), then its per-core IPI. */
        word = core;
        address_space_write(&address_space_memory, tcb + 0x94,
                             MEMTXATTRS_UNSPECIFIED, &word, 4);
        address_space_write(&address_space_memory, 0x20900 + core * 4,
                             MEMTXATTRS_UNSPECIFIED, &tcb, 4);
        address_space_write(&address_space_memory, 0x2004c + core * 4,
                             MEMTXATTRS_UNSPECIFIED, &tcb, 4);

        if (currents[core] != 0) {
            uint32_t st = 0, mark = 0;

            address_space_read(&address_space_memory,
                               currents[core] + 0xec,
                               MEMTXATTRS_UNSPECIFIED, &st, 4);
            if ((st & 0xff) == 0x10u) {
                address_space_read(&address_space_memory,
                                   currents[core] + 0x98,
                                   MEMTXATTRS_UNSPECIFIED, &mark, 4);
                mark |= 0x8000u;
                address_space_write(&address_space_memory,
                                    currents[core] + 0x98,
                                    MEMTXATTRS_UNSPECIFIED, &mark, 4);
                mark = 0;
                address_space_write(&address_space_memory,
                                    0x20040 + core * 4,
                                    MEMTXATTRS_UNSPECIFIED, &mark, 4);
            }
        }

        {
            /* Target-list SGI 0 (filter 0, CPUTargetList = 1 << core)
             * delivers the reschedule IPI directly to the chosen core. */
            uint32_t sgir = 1u << (16 + core);
            CPUState *saved = current_cpu;

            current_cpu = first_cpu;
            address_space_write(&address_space_memory,
                                PVC03V_GIC_DIST + 0xf00,
                                MEMTXATTRS_UNSPECIFIED, &sgir, 4);
            current_cpu = saved;
        }
        break;
    }
out:
    timer_mod(s->sched_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 50);
}

/*
 * Bring-up: resource-service completion stub.
 *
 * The phase-3 UI initialisation asks the resource service to load the
 * 0x1800-byte helper blob at 0x8C98940 (L=108).  That blob lives in
 * the real resource partition, which is absent from the synthetic
 * flash image; the SRAM helper stub above replaces its entry point,
 * but the request object at 0x8C988C0 still waits for the service to
 * signal completion at 0x8C988C8.  Once the media phase has queued
 * its first channel request (channel 2 buffer non-zero), report the
 * request as completed so the loader returns and the phase-3 body can
 * continue.  The stub stands in only for the missing resource service;
 * the helper's own entry point is still the two-case stub.  Gate:
 * RTOS exception vectors live and a request is pending.
 * PVC03V_RES_SVC_STUB=0 disables.
 */
static void pvc03v_res_service_stub(void *opaque)
{
    PVC03VState *s = opaque;
    uint32_t vec = 0, buf = 0, waiter = 0;
    uint8_t done = 0;
    int ch;

    address_space_read(&address_space_memory, 0x448,
                       MEMTXATTRS_UNSPECIFIED, &vec, 4);
    if (vec == 0x06280000u) {
        address_space_read(&address_space_memory,
                           0x9112738 + 2 * 0x48 + 4,
                           MEMTXATTRS_UNSPECIFIED, &buf, 4);
        address_space_read(&address_space_memory, 0x8C988C4,
                           MEMTXATTRS_UNSPECIFIED, &waiter, 4);
        address_space_read(&address_space_memory, 0x8C988C8,
                           MEMTXATTRS_UNSPECIFIED, &done, 1);
        if (buf != 0 && waiter != 0 && done == 0) {
            done = 1;
            address_space_write(&address_space_memory, 0x8C988C8,
                                MEMTXATTRS_UNSPECIFIED, &done, 1);
        }
        /* The media channel driver queues a transfer into the software
         * channel block at 0x9112738 (0x48 bytes per channel) and waits
         * for the TX pump worker to clear the busy byte.  The pump is
         * itself gated on an unmodelled external device, so instead
         * retire each in-flight transfer as if the hardware had
         * completed it: clear busy and raise the shared completion
         * flag 0x8AB1212.  This lets the sender take its success path
         * instead of the timeout/abort path, which self-deadlocks on
         * the channel mutex (stop/restart re-acquires the lock the
         * caller still holds). */
        for (ch = 0; ch < 5; ch++) {
            uint8_t busy = 0, one = 1;

            address_space_read(&address_space_memory,
                               0x9112738 + ch * 0x48,
                               MEMTXATTRS_UNSPECIFIED, &busy, 1);
            if (busy == 1) {
                busy = 0;
                address_space_write(&address_space_memory,
                                    0x9112738 + ch * 0x48,
                                    MEMTXATTRS_UNSPECIFIED, &busy, 1);
                address_space_write(&address_space_memory, 0x8AB1212,
                                    MEMTXATTRS_UNSPECIFIED, &one, 1);
            }
        }
        /* Bring-up experiment (PVC03V_SKIP_MEDIA_INIT=1, default off):
         * elide the two media-channel init calls in the phase-3 body.
         * The TX path needs an external device that is not modelled and
         * self-deadlocks on the channel mutex during its abort/restart
         * sequence; this one-shot rewrites the calls at VA 0x63C8A72
         * and 0x63C8A76 (PA 0x863C8A72/0x863C8A76) to
         * "movs r0,#0 ; nop" so the boot can proceed to the worker and
         * tick-init stages.  RAM-only; the official image file is not
         * modified.  This is an experiment: default off. */
        if (!s->media_patch_done) {
            const char *skip = getenv("PVC03V_SKIP_MEDIA_INIT");

            if (skip && strcmp(skip, "0") != 0) {
                uint32_t insn = 0xBF002000u;  /* movs r0,#0 ; nop */

                address_space_write(&address_space_memory, 0x863C8A72,
                                    MEMTXATTRS_UNSPECIFIED, &insn, 4);
                address_space_write(&address_space_memory, 0x863C8A76,
                                    MEMTXATTRS_UNSPECIFIED, &insn, 4);
                s->media_patch_done = true;
            }
        }

        /* Bring-up experiment (PVC03V_SKIP_RES_SVC=1, default off):
         * elide the resource-service call at VA 0x63C8A7A
         * (PA 0x863C8A7A).  Its worker waits forever on a service
         * semaphore whose poster lives in the resource-service worker
         * ecosystem that is not modelled yet.  Rewriting the call to
         * "movs r0,#0 ; nop" tests whether the rest of the boot
         * (worker 0x11C start chain and tick-init) is independent of
         * that service.  RAM-only; the official image file is not
         * modified. */
        if (!s->res_patch_done) {
            const char *skip = getenv("PVC03V_SKIP_RES_SVC");

            if (skip && strcmp(skip, "0") != 0) {
                uint32_t insn = 0xBF002000u;  /* movs r0,#0 ; nop */

                address_space_write(&address_space_memory, 0x863C8A7A,
                                    MEMTXATTRS_UNSPECIFIED, &insn, 4);
                s->res_patch_done = true;
            }
        }
        /* Bring-up experiment (PVC03V_SKIP_PARK=1, default off):
         * the RTOS parks CPU0 (GICC CTLR=0, online bit cleared, WFI
         * loop at 0x64A85BC) via command 15, while all SPIs 32..63
         * (including SP804 IRQ 36) are explicitly targeted to CPU0.
         * The parked core can never take the timer that would expire
         * the phase-3 sleep.  Patch the park handler entry to "bx lr"
         * so the command becomes a no-op and CPU0 stays online.
         * RAM-only; the official image file is not modified. */
        if (!s->park_patch_done) {
            const char *skip = getenv("PVC03V_SKIP_PARK");

            if (skip && strcmp(skip, "0") != 0) {
                uint16_t insn = 0x4770;  /* bx lr */

                address_space_write(&address_space_memory, 0x864A8580,
                                    MEMTXATTRS_UNSPECIFIED, &insn, 2);
                s->park_patch_done = true;
            }
        }
        /* Bring-up experiment (PVC03V_SKIP_CONSOLE=1, default off):
         * the RTOS console/log path (VA 0x66CE2C2) enqueues a record
         * to software channel 4 and then waits forever on event group
         * 19 for the channel pump to complete the transfer.  The pump
         * is part of the media/service worker ecosystem that is not
         * modelled, so the phase-3 body parks here just before the
         * worker-0x11C start chain.  Rewrite the function entry to
         * "movs r0,#0 ; bx lr" so logging becomes a no-op that
         * reports success; the boot can then reach worker 0x11C and
         * tick-init.  RAM-only; the official image file is not
         * modified. */
        if (!s->console_patch_done) {
            const char *skip = getenv("PVC03V_SKIP_CONSOLE");

            if (skip && strcmp(skip, "0") != 0) {
                uint32_t insn = 0x47702000u;  /* movs r0,#0 ; bx lr */

                address_space_write(&address_space_memory, 0x866CE2C2,
                                    MEMTXATTRS_UNSPECIFIED, &insn, 4);
                s->console_patch_done = true;
            }
        }
        /* Bring-up experiment (PVC03V_SKIP_SVC_WAIT=1, default off):
         * command 0x810c is a local service-domain call whose handler
         * queues the work to the log/trace worker ecosystem.  That
         * worker is READY but never dispatched in this pre-UI world,
         * so the synchronous completion wait at 0x6786fca would park
         * the phase-3 thread forever.  Skip just that wait (the
         * surrounding code is otherwise unchanged), letting the boot
         * continue to the worker-0x11c/tick-init chain.  RAM-only. */
        if (!s->svc_wait_patch_done) {
            const char *skip = getenv("PVC03V_SKIP_SVC_WAIT");

            if (skip && strcmp(skip, "0") != 0) {
                /* movs r0,#0 ; str r0,[sp,#N] -- the skipped wait
                 * normally stores the service result in [sp+N] and
                 * the caller returns that word; leaving it
                 * uninitialised made the caller dereference stack
                 * garbage (DFAR 0x17f81460).  Apply to the 0x810c and
                 * 0x810e remote-service RPC waits (0x06786FCA, 0x06786F48,
                 * 0x0673C9E2, 0x0673CB14). */
                uint32_t insn24 = 0x90062000u; /* str r0, [sp, #24] */
                uint32_t insn32 = 0x90082000u; /* str r0, [sp, #32] */
                uint32_t insn36 = 0x90092000u; /* str r0, [sp, #36] */

                address_space_write(&address_space_memory, 0x86786FCA,
                                    MEMTXATTRS_UNSPECIFIED, &insn24, 4);
                address_space_write(&address_space_memory, 0x86786F48,
                                    MEMTXATTRS_UNSPECIFIED, &insn32, 4);
                address_space_write(&address_space_memory, 0x8673C9E2,
                                    MEMTXATTRS_UNSPECIFIED, &insn36, 4);
                address_space_write(&address_space_memory, 0x8673CB14,
                                    MEMTXATTRS_UNSPECIFIED, &insn24, 4);
                s->svc_wait_patch_done = true;
            }
        }
    }
    timer_mod(s->res_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20);
}

/*
 * Bring-up tick source (PVC03V_TICK_SGI14=1, default off).
 *
 * tick-init publishes the per-core tick descriptor at 0x090EDB04:
 * [base] = base, [base + 4] = base and [base + 0x474] = 14, the SGI
 * number used for the per-core tick.  The real generator is the custom
 * timer engine at 0x80121000/0x80122000, which this machine model does
 * not implement yet, so no SGI 14 is ever sent and the RTOS tick never
 * fires (descriptor + GIC enable are present, but no tick interrupts).
 * Emit the firmware's own per-core tick IPI for as long as the
 * descriptor is live: filter 1 reaches cores 1..3 and filter 2 reaches
 * the borrowed cpu0.  The SGIR write is the same GIC path the
 * firmware's own IPI uses; only the missing hardware's side effect is
 * modelled.
 */
static void pvc03v_tick_sgi14(void *opaque)
{
    PVC03VState *s = opaque;
    uint32_t base = 0, irq = 0, sgir;
    CPUState *saved;

    address_space_read(&address_space_memory, 0x090EDB04,
                       MEMTXATTRS_UNSPECIFIED, &base, 4);
    if (base == 0x090EDB04u) {
        address_space_read(&address_space_memory, 0x090EDB04 + 0x474,
                           MEMTXATTRS_UNSPECIFIED, &irq, 4);
        if (irq == 14u) {
            saved = current_cpu;
            current_cpu = first_cpu;
            sgir = 0x0100000Eu; /* filter 1: SGI 14 to cores 1..3 */
            address_space_write(&address_space_memory,
                                PVC03V_GIC_DIST + 0xf00,
                                MEMTXATTRS_UNSPECIFIED, &sgir, 4);
            sgir = 0x0200000Eu; /* filter 2: SGI 14 to cpu0 */
            address_space_write(&address_space_memory,
                                PVC03V_GIC_DIST + 0xf00,
                                MEMTXATTRS_UNSPECIFIED, &sgir, 4);
            current_cpu = saved;
        }
    }
    timer_mod(s->tick_sgi_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
}

static void pvc03v_gfx_update(void *opaque)
{
    pvc03v_osd_refresh(opaque);
}

static const GraphicHwOps pvc03v_gfx_ops = {
    .gfx_update = pvc03v_gfx_update,
};

/*
 * Bring-up shim (PVC03V_LCD_VD_SHIM, default enabled, =0 to disable).
 *
 * The UI pipeline parks because the LCD power-sequence state machine is
 * advanced by the display controller's VD (vertical drive) interrupt
 * layer, which this machine model does not implement.  Static and
 * runtime analysis (see notes/QEMU.md) shows the layer is wired at
 * runtime: no code literal or RAM word anywhere references the layer's
 * entry points (VD handler 0x0648FDD8, VD advance callback 0x0648FE52),
 * so on this model nothing ever invokes them.  The layer's whole
 * guest-visible effect is a three-step state walk:
 *
 *   start   (0x06481598): [0x08AB4860+0x2C] 1 -> 2   (requires the
 *                         armed state machine; a struct-field copy at
 *                         0x06486948 and a mode query at 0x06480B9E
 *                         are RAM-only and skipped here)
 *   advance (0x064815C8): [0x08AB4860+0x2C] 2 -> 3 and event 8
 *                         (the registered event handler 0x0647DCF6
 *                         answers id 8 by storing 1 at
 *                         [0x08A9C7E8+0x10])
 *   advance again:        [0x08AB4860+0x2C] 3 -> 4 and event 9
 *                         (the handler stores 2 -- the value the LCD
 *                         sequence thread 0x0647DD0C polls for), then
 *                         clears the one-shot handler slot
 *                         [0x08AB4860+0x30], copies the mode record
 *                         ([+0x0C] -> [+0x10]) and bumps the frame
 *                         counter at 0x09119710.
 *
 * Everything downstream runs as genuine guest code: the LCD sequence
 * thread (uiTSK island timer case) wakes from its step-6 poll, walks
 * the remaining panel steps, and the AVIO engine completes
 * AVIO_ChangeVFmt.  This timer reproduces the three state writes in the
 * handler's own order and pacing, plus the one group flag the real
 * advance layer raises at its last step (see the flag poke below).
 */
static void pvc03v_lcd_vd_shim(void *opaque)
{
    PVC03VState *s = opaque;
    uint32_t vec = 0, handler = 0, state = 0, seq = 0, word = 0, cur = 0;

    /* Gate on the RTOS vector install exactly like the sched tickle. */
    address_space_read(&address_space_memory, 0x448,
                        MEMTXATTRS_UNSPECIFIED, &vec, 4);
    if (vec == 0x06280000u) {
        address_space_read(&address_space_memory, 0x08AB4860 + 0x30,
                           MEMTXATTRS_UNSPECIFIED, &handler, 4);
        address_space_read(&address_space_memory, 0x08AB4860 + 0x2c,
                           MEMTXATTRS_UNSPECIFIED, &state, 4);
        address_space_read(&address_space_memory, 0x08A9C7E8 + 0x10,
                           MEMTXATTRS_UNSPECIFIED, &seq, 4);

        /*
         * Bring-up: raise the display-transition completion flag.
         *
         * The real advance routine (0x064815C8) raises mask 0x80 in
         * event group A when it moves the display state from 3 to 4.
         * The AVIO parameter-apply path (0x064813DA) waits for that flag
         * with mode-1 semantics on the same group; since this shim feeds
         * the state walk directly, the flag would otherwise never be
         * raised and that thread would block.
         *
         * Group A is selected by the handle stored at 0x06F49724.  The
         * RTOS maps a handle to its object through the static table at
         * 0x08E18D80 (object = table[handle - 1], flag word at +8).
         * Validate the handle, the object pointer and its alignment
         * before touching memory.  Re-arming the bit every tick is
         * harmless: the poll loop only waits on 0x0001000F, and a
         * successful mode-1 wait consumes the bit through the guest's
         * own wait/clear sequence.
         */
        pvc03v_rtos_prearm_flg(0x06F49724u, 0x80u);
        pvc03v_rtos_prearm_flg(0x06F49728u, 0x3u);
        /*
         * Bring-up: Core-3 (Linux) resume/init handshake event group
         * (*0x06F498F0).  Task 0x115 (UI mode controller, 0x066C14C0) and
         * Task 0x116 (0x063BC707) both wait infinitely on mask 0x30 of this
         * flag group, which is normally set by TCB#280 (0x0644CDFF) once
         * Core 3 replies "resume ok" at 0x80128008.  Since Core 3 stays
         * parked in loader3, pre-arm bits 0x3F so both tasks proceed.
         * PVC03V_LINUX_HS_STUB=0 disables.
         */
        if (getenv("PVC03V_LINUX_HS_STUB") == NULL ||
            strcmp(getenv("PVC03V_LINUX_HS_STUB"), "0") != 0) {
            uint32_t ret0 = 0x47702000u; /* movs r0, #0 ; bx lr */

            /* Trigger all 5 NAND resource-staging waves (TCB#253 0x06548f6a
             * waits on *0x06F498B4 bits 0..4 before loading banks 0..4 and
             * raising *0x06F498B8 = 0x7FFFFFFF to wake UI controller TCB#284). */
            pvc03v_rtos_prearm_flg(0x06F498B4u, 0x1Fu);
            pvc03v_rtos_prearm_flg(0x06F498F0u, 0x3Fu);
            /* Core-3 Linux IPC ring check (0x068C3B14): report offline (0)
             * so callers skip waiting forever for unmodelled Core-3 replies. */
            address_space_write(&address_space_memory, 0x868C3B14,
                                MEMTXATTRS_UNSPECIFIED, &ret0, 4);
        }

        if (state >= 4u) {
            /* Completed (by us or by the guest): idle until the guest
             * re-arms the state machine at 1. */
            s->lcd_vd_phase = 0;
        } else if (handler != 0x0647DCF7u) {
            /* One-shot handler not armed: nothing to feed. */
            s->lcd_vd_phase = 0;
        } else if (s->lcd_vd_phase == 0) {
            if (state == 1u && seq == 0u) {
                /* VD start: state machine 1 -> 2. */
                word = 2;
                address_space_write(&address_space_memory,
                                   0x08AB4860 + 0x2c,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                s->lcd_vd_phase = 1;
            }
        } else if (s->lcd_vd_phase == 1) {
            if (state == 2u) {
                /* First advance: 2 -> 3 plus event 8. */
                word = 3;
                address_space_write(&address_space_memory,
                                   0x08AB4860 + 0x2c,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                word = 1;
                address_space_write(&address_space_memory,
                                   0x08A9C7E8 + 0x10,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                s->lcd_vd_phase = 2;
            }
        } else if (s->lcd_vd_phase == 2) {
            if (state == 3u) {
                /* Second advance: 3 -> 4 plus event 9, one-shot clear,
                 * mode-record copy and frame counter bump. */
                word = 4;
                address_space_write(&address_space_memory,
                                   0x08AB4860 + 0x2c,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                word = 2;
                address_space_write(&address_space_memory,
                                   0x08A9C7E8 + 0x10,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                word = 0;
                address_space_write(&address_space_memory,
                                   0x08AB4860 + 0x30,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                address_space_read(&address_space_memory,
                                   0x08AB4860 + 0x0c,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                address_space_read(&address_space_memory,
                                   0x08AB4860 + 0x10,
                                   MEMTXATTRS_UNSPECIFIED, &cur, 4);
                if (word != cur) {
                    address_space_write(&address_space_memory,
                                       0x08AB4860 + 0x10,
                                       MEMTXATTRS_UNSPECIFIED, &word, 4);
                }
                address_space_read(&address_space_memory, 0x09119710,
                                   MEMTXATTRS_UNSPECIFIED, &word, 4);
                word++;
                address_space_write(&address_space_memory, 0x09119710,
                                    MEMTXATTRS_UNSPECIFIED, &word, 4);
                s->lcd_vd_phase = 0;
            }
        }
    }
    timer_mod(s->lcd_vd_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20);
}

/*
 * Bring-up experiment (PVC03V_OSD_SELFTEST=1, default off):
 * run the official factory OSD self-test through the guest CPU.
 *
 * Resource file L=4 (physical blocks 220/221, loaded at 0x0633E700)
 * contains the factory display test at flat 0x06372000.  Guest code at
 * that address fills the two OSD planes 0x8DC00000 / 0x8DF00000 with the
 * official display-test pattern and raises the D1/D2/D3 handshake word
 * at 0x8F7F1000.  In the normal boot nothing calls it (it belongs to the
 * factory/service command path), so the planes stay untouched.
 *
 * This shim redirects the first loop iteration of the AVIO poll thread
 * (0x06483060, reached once per boot) through a small trampoline that
 * calls the test and then replays the two displaced instructions.  The
 * trampoline lives in a 0xff-filled gap inside the loaded L=4 image
 * (0x06350400).  As soon as the test raises its D1 handshake, the
 * original instructions are restored, so the redirection happens once.
 * Guest code and data are otherwise unchanged; this follows the same
 * clearly-marked RAM-patch approach as the SKIP_* bring-up experiments.
 */
static void pvc03v_osd_selftest(void *opaque)
{
    PVC03VState *s = opaque;
    uint32_t vec = 0, code = 0, magic = 0;

    address_space_read(&address_space_memory, 0x448,
                       MEMTXATTRS_UNSPECIFIED, &vec, 4);
    if (vec != 0x06280000u) {
        goto rearm;
    }

    if (s->osd_selftest_phase == 0) {
        /* Wait until the resource module that holds the test is loaded. */
        address_space_read(&address_space_memory, 0x86372000,
                           MEMTXATTRS_UNSPECIFIED, &code, 4);
        if (code != 0x4826b5ffu) {
            goto rearm;
        }
        {
            static const uint8_t tramp[12] = {
                0x21, 0xf0, 0xfe, 0xfd,     /* bl 0x06372000   */
                0x20, 0x68,                 /* ldr r0,[r4]     */
                0x01, 0x22,                 /* movs r2,#1      */
                0x32, 0xf1, 0x39, 0xbe,     /* b.w 0x0648307e  */
            };
            static const uint8_t patch[4] = {
                0xcd, 0xf6, 0xc1, 0xf9,     /* bl 0x06350400   */
            };

            address_space_write(&address_space_memory, 0x86350400,
                                MEMTXATTRS_UNSPECIFIED, tramp, sizeof(tramp));
            address_space_write(&address_space_memory, 0x8648307a,
                                MEMTXATTRS_UNSPECIFIED, patch, sizeof(patch));
        }
        s->osd_selftest_phase = 1;
    } else if (s->osd_selftest_phase == 1) {
        address_space_read(&address_space_memory, 0x8F7F1000,
                           MEMTXATTRS_UNSPECIFIED, &magic, 4);
        if (magic == 0xd1d1d1d1u || magic == 0xd2d2d2d2u ||
            magic == 0xd3d3d3d3u) {
            static const uint8_t orig[4] = {
                0x20, 0x68, 0x01, 0x22,     /* ldr r0,[r4]; movs r2,#1 */
            };

            address_space_write(&address_space_memory, 0x8648307a,
                                MEMTXATTRS_UNSPECIFIED, orig, sizeof(orig));
            s->osd_selftest_phase = 2;
            return;
        }
    } else {
        return;
    }

rearm:
    timer_mod(s->osd_selftest_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 50);
}

static void pvc03v_reset(void *opaque)
{
    PVC03VState *s = opaque;
    int i;

    s->key_state = 0;
    s->key_latch = 0;
    s->key_irq_enable = 0;
    pvc03v_key_update_irq(s);
    memset(s->dmp_c1_regs, 0, sizeof(s->dmp_c1_regs));
    memset(s->dmp_c2_regs, 0, sizeof(s->dmp_c2_regs));
    memset(s->dmp_grad_lut, 0, sizeof(s->dmp_grad_lut));
    s->dmp_grad_idx = 0;
    s->dmp_fb_active = false;
    s->dmp_surface_resized = false;

    if (s->demo_mode) {
        for (i = 0; i < s->num_cpus; i++) {
            ARMCPU *cpu = &s->cpus[i];
            CPUClass *cc = CPU_GET_CLASS(cpu);

            cpu->env.cp15.cpacr_el1 = 0x00F00000;
            cpu->env.vfp.xregs[ARM_VFP_FPEXC] = 0x40000000;
            cc->set_pc(CPU(cpu), PVC03V_DEMO_BASE);
        }
        return;
    }

    /* All four cores enter the boot image at its link address.  loader3
     * dispatches cores from there; loader1 does the same via MPIDR. */
    if (s->kernel_loaded) {
        static const uint32_t nand_probe_ok = 0x47702000; /* movs r0,#0; bx lr */
        /*
         * Direct loader3 boot shortcut: loader1/loader2 normally leave the
         * per-core "present" bits and the delay-engine table in low RAM.
         * Seed both so loader3 can run without the full NAND chain.  The
         * full chain (PVC03V_BOOT=loader1) leaves low RAM untouched.
         */
        uint8_t *low = memory_region_get_ram_ptr(&s->low_ram);
        uint8_t *sram = memory_region_get_ram_ptr(&s->sram);

        memset(s->nand_regs, 0, sizeof(s->nand_regs));
        memset(s->nand_dma_ipc_regs, 0, sizeof(s->nand_dma_ipc_regs));
        s->pwr_gpio_reg = 0;
        s->nand_regs[0x1c] = 0xff;
        s->nand_regs[0x1d] = 0xff;
        /* Bring-up shim: the official RTOS NAND driver probes the chip by
         * issuing the 0x8006 "read ID" trigger and reading the ID halfword
         * at +0x08.  The real camera's chip ID is not otherwise modeled;
         * fabricate a Toshiba 0x98:0xD3 pair (the driver accepts makers
         * {0xad,0x01,0x2c,0x98,0xec,0xef} and this device family) so the
         * probe succeeds.  Override with PVC03V_NAND_ID=0xXXXX. */
        s->nand_id = 0xd398;
        {
            const char *idenv = getenv("PVC03V_NAND_ID");

            if (idenv && idenv[0]) {
                s->nand_id = (uint32_t)strtoul(idenv, NULL, 0) & 0xffff;
            }
        }
        s->nand_addr = 0;
        s->nand_page = 0;
        s->nand_block = 0;
        s->nand_pos = 0;
        pvc03v_nand_fifo_clear(s);
        pvc03v_nand_wr_reset(s);
        s->nand_status_fail = false;
        s->nand_fifo_head = 0;
        s->nand_fifo_tail = 0;
        s->nand_fifo_count = 0;
        s->nand_blk_off = 0;
        s->nand_blk_pos = 0;
        s->nand_blk_active = false;
        s->nand_meta_active = false;
        s->nand_meta_pos = 0;
        s->bootwin_code = 0;
        s->ddr_handshake = 0;
        memset(s->ddr_phy_regs, 0, sizeof(s->ddr_phy_regs));
        memory_region_set_enabled(&s->sram_window, false);
        memory_region_set_enabled(&s->low_ram, true);

        if (!s->boot_loader1) {
        *(uint32_t *)(low + 0x6FF8) = (uint32_t)(PVC03V_TICK_BASE - 4);
        *(uint32_t *)(low + 0x6FFC) = (uint32_t)(PVC03V_TICK_BASE - 4);
        *(uint32_t *)(sram + 0x29CF0) = 0x08080808;
        /* Pre-publish the secondary-core entry so they do not race ahead of
         * core0's mailbox writes, fall into WFI, and sleep forever. */
        *(uint32_t *)(sram + 0x29CE0) = 0x00004770;  /* Thumb bx lr shim */
        *(uint32_t *)(sram + 0x29CE4) = 0x00000330;
        *(uint32_t *)(sram + 0x29CE8) = 0x00000330;
        *(uint32_t *)(sram + 0x29CEC) = 0x00000330;

        /* loader3's serial-channel pointer table (normally staged by the
         * earlier boot stages from image3). */
        for (i = 0; i < PVC03V_FWUART_COUNT; i++) {
            *(uint32_t *)(low + 0x97F8 + i * 4) =
                (uint32_t)(PVC03V_FWUART_BASE + i * PVC03V_FWUART_STRIDE);
        }

        /* Bring-up shim: loader3 probes the NAND part before dispatching the
         * RTOS, and our NAND controller is not modeled yet.  Return "probe
         * succeeded" so the rest of the boot chain can be exercised.  Set
         * PVC03V_NAND_BYPASS=0 to disable once the NAND model lands. */
        if (!getenv("PVC03V_NAND_BYPASS") ||
            strcmp(getenv("PVC03V_NAND_BYPASS"), "0") != 0) {
            address_space_write(&address_space_memory, 0x80005DC8,
                                MEMTXATTRS_UNSPECIFIED,
                                &nand_probe_ok, sizeof(nand_probe_ok));
        }

        /* The RTOS uses the SP804 second timer as a free-running 32-bit
         * timebase (board table [0x06FF2A50][1] = 0x7F020020).  The full
         * boot chain primes it; when booting program directly, start both
         * counters of every SP804 block in free-running mode. */
        for (i = 0; i < PVC03V_SP804_COUNT; i++) {
            uint64_t base = PVC03V_SP804_BASE + i * PVC03V_SP804_STRIDE;
            uint32_t ctrl = 0x82; /* ENABLE | 32BIT, free-running */

            address_space_write(&address_space_memory, base + 0x0C,
                                MEMTXATTRS_UNSPECIFIED, &ctrl, sizeof(ctrl));
            address_space_write(&address_space_memory, base + 0x2C,
                                MEMTXATTRS_UNSPECIFIED, &ctrl, sizeof(ctrl));
        }
        }

        for (i = 0; i < s->num_cpus; i++) {
            ARMCPU *cpu = &s->cpus[i];
            CPUClass *cc = CPU_GET_CLASS(cpu);

            /* The normal boot chain enables CP10/CP11 and FPEXC before the
             * RTOS starts; when booting program directly, do it for it. */
            cpu->env.cp15.cpacr_el1 = 0x00F00000;
            cpu->env.vfp.xregs[ARM_VFP_FPEXC] = 0x40000000;

            cc->set_pc(CPU(cpu), s->boot_loader1 ? 0 : PVC03V_RAM_BASE);
        }
    }
}

/* ---- out-of-band service channel -------------------------------------
 * The real camera exposes a vendor USB endpoint for diagnostics.  QEMU
 * cannot be a USB peripheral, so PVC03V_SVC attaches the same fixed-size
 * request/reply protocol to a chardev (normally a Unix socket).  The
 * transport is intentionally outside the guest CPU: it reads/writes guest
 * RAM like the service firmware does, without modifying the official
 * boot chain or requiring guest-side code.
 */

static uint16_t pvc03v_svc_le16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

static uint32_t pvc03v_svc_le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t pvc03v_svc_checksum(const uint8_t *p, size_t len)
{
    unsigned sum = 0;
    size_t i;

    for (i = 1; i + 2 < len; i++) {
        sum += p[i];
    }
    return sum & 0xff;
}

static void pvc03v_svc_finish(uint8_t *reply, size_t len)
{
    reply[len - 2] = pvc03v_svc_checksum(reply, len);
    reply[len - 1] = 0;
}

static void pvc03v_svc_handle(PVC03VState *s, const uint8_t *req, size_t len)
{
    uint8_t reply[1030];
    size_t rlen = req[0] == 0x01 ? 1030 : 16;
    uint8_t op = req[3];
    uint32_t addr;
    uint16_t value;
    MemTxResult res;

    memset(reply, 0, sizeof(reply));
    reply[0] = req[0];
    reply[1] = 0x00;
    reply[2] = 0xff;

    if (req[len - 1] != 0 ||
        req[len - 2] != pvc03v_svc_checksum(req, len)) {
        if (s->svc_trace) {
            error_report("pvc03v.svc: bad checksum op=0x%02x", op);
        }
        reply[3] = 0x00;
        pvc03v_svc_finish(reply, rlen);
        qemu_chr_fe_write_all(&s->svc_chr, reply, rlen);
        return;
    }

    switch (op) {
    case 0x5c: {
        uint32_t end;

        if (len != 1030) {
            reply[3] = 0x00;
            break;
        }
        addr = pvc03v_svc_le32(req + 4);
        end = pvc03v_svc_le32(req + 8);
        if (end < addr || end - addr != 1024 || (addr & 1023)) {
            if (s->svc_trace) {
                error_report("pvc03v.svc: bad 0x5c range 0x%08x..0x%08x",
                             addr, end);
            }
            reply[3] = 0x00;
            break;
        }
        res = address_space_read(&address_space_memory, addr,
                                 MEMTXATTRS_UNSPECIFIED, reply + 4, 1024);
        if (res != MEMTX_OK) {
            if (s->svc_trace) {
                error_report("pvc03v.svc: 0x5c read failed at 0x%08x", addr);
            }
            reply[3] = 0x00;
            break;
        }
        reply[3] = 0x05;
        if (s->svc_trace) {
            error_report("pvc03v.svc: read 0x%08x (1 KiB)", addr);
        }
        break;
    }
    case 0x9b:
        addr = pvc03v_svc_le32(req + 4);
        res = address_space_read(&address_space_memory, addr,
                                 MEMTXATTRS_UNSPECIFIED, &value, 2);
        if (res != MEMTX_OK) {
            reply[3] = 0x00;
            break;
        }
        reply[3] = 0x36;
        reply[4] = value & 0xff;
        reply[5] = value >> 8;
        if (s->svc_trace) {
            error_report("pvc03v.svc: read16 0x%08x = 0x%04x", addr, value);
        }
        break;
    case 0x9c:
        addr = pvc03v_svc_le32(req + 4);
        value = pvc03v_svc_le16(req + 8);
        res = address_space_write(&address_space_memory, addr,
                                  MEMTXATTRS_UNSPECIFIED, &value, 2);
        if (res != MEMTX_OK) {
            reply[3] = 0x00;
            break;
        }
        reply[3] = 0x01;
        if (s->svc_trace) {
            error_report("pvc03v.svc: write16 0x%08x = 0x%04x", addr, value);
        }
        break;
    default:
        if (s->svc_trace) {
            error_report("pvc03v.svc: unsupported op=0x%02x", op);
        }
        reply[3] = 0x00;
        break;
    }

    pvc03v_svc_finish(reply, rlen);
    qemu_chr_fe_write_all(&s->svc_chr, reply, rlen);
}

static int pvc03v_svc_can_read(void *opaque)
{
    PVC03VState *s = opaque;

    return sizeof(s->svc_buf) - s->svc_len;
}

static void pvc03v_svc_read(void *opaque, const uint8_t *buf, int size)
{
    PVC03VState *s = opaque;

    if (size <= 0 || (size_t)size > sizeof(s->svc_buf) - s->svc_len) {
        return;
    }
    memcpy(s->svc_buf + s->svc_len, buf, size);
    s->svc_len += size;

    while (s->svc_len >= 4) {
        size_t need = s->svc_buf[0] == 0x01 ? 1030 : 16;

        if (s->svc_len < need) {
            break;
        }
        pvc03v_svc_handle(s, s->svc_buf, need);
        memmove(s->svc_buf, s->svc_buf + need, s->svc_len - need);
        s->svc_len -= need;
    }
}

static void pvc03v_svc_init(PVC03VState *s)
{
    const char *id = getenv("PVC03V_SVC_CHARDEV");
    Chardev *chr;

    if (!id || !id[0]) {
        id = "pvc03v-svc";
    }
    chr = qemu_chr_find(id);
    if (!chr) {
        error_report("pvc03v: PVC03V_SVC=1 but chardev '%s' does not exist",
                     id);
        exit(1);
    }
    if (!qemu_chr_fe_init(&s->svc_chr, chr, &error_fatal)) {
        error_report("pvc03v: cannot attach service chardev '%s'", id);
        exit(1);
    }
    s->svc_trace = getenv("PVC03V_SVC_TRACE") != NULL &&
                   strcmp(getenv("PVC03V_SVC_TRACE"), "0") != 0;
    qemu_chr_fe_set_handlers(&s->svc_chr, pvc03v_svc_can_read,
                             pvc03v_svc_read, NULL, NULL, s, NULL, true);
}

static void pvc03v_unimp(MachineState *machine, const char *name,
                         hwaddr base, hwaddr size)
{
    DeviceState *dev = qdev_new(TYPE_UNIMPLEMENTED_DEVICE);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint64(dev, "size", size);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, base);
}

/* Boot-ROM assist: the real boot ROM leaves the program payload in DDR
 * before image3 starts.  When PVC03V_NAND_BOOT=1 is set, unpack it directly
 * from the NAND program slot (default page 256) instead of requiring host
 * -device loader. */
static void pvc03v_nand_preload_program(PVC03VState *s)
{
    const char *enable = getenv("PVC03V_NAND_BOOT");
    const char *page_env = getenv("PVC03V_NAND_BOOT_PAGE");
    const char *size_env = getenv("PVC03V_NAND_BOOT_SIZE");
    const char *path = getenv("PVC03V_FLASH");
    static const uint32_t qoff[4] = { 0, 534, 1060, 1586 };
    uint32_t page = page_env ? strtoul(page_env, NULL, 0) : 256;
    uint32_t size = size_env ? strtoul(size_env, NULL, 0) : 0x00fe7000;
    uint32_t pages, p, q;
    uint64_t base;
    gchar *data = NULL;
    gsize data_len = 0;
    uint8_t *dst;

    if (!enable || !strcmp(enable, "0")) {
        return;
    }
    if (size == 0 || (size & 0x7ff)) {
        error_report("pvc03v: PVC03V_NAND_BOOT_SIZE must be a nonzero "
                     "multiple of 2048");
        exit(1);
    }
    if (!path || !g_file_get_contents(path, &data, &data_len, NULL)) {
        error_report("pvc03v: PVC03V_NAND_BOOT requires a readable "
                     "PVC03V_FLASH image");
        exit(1);
    }
    pages = size / 2048;
    base = (uint64_t)page * PVC03V_NAND_PAGE_SIZE;
    if (base + (uint64_t)pages * PVC03V_NAND_PAGE_SIZE > data_len) {
        error_report("pvc03v: NAND boot program pages %u..%u exceed flash "
                     "length %zu", page, page + pages - 1, data_len);
        exit(1);
    }

    dst = g_malloc(size);
    memset(dst, 0xff, size);
    for (p = 0; p < pages; p++) {
        for (q = 0; q < 4; q++) {
            memcpy(dst + (size_t)p * 2048 + q * 512,
                   data + base + (size_t)p * PVC03V_NAND_PAGE_SIZE + qoff[q],
                   512);
        }
    }
    address_space_write(&address_space_memory, 0x86280000,
                        MEMTXATTRS_UNSPECIFIED, dst, size);
    error_report("pvc03v.nand: preloaded program %u bytes from NAND page %u "
                 "to 0x86280000", size, page);
    g_free(dst);
    g_free(data);
}

static void pvc03v_init(MachineState *machine)
{
    PVC03VState *s = PVC03V_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    int i;

    if (machine->ram_size != PVC03V_RAM_SIZE) {
        error_report("pvc03v: RAM size must be %" PRIu64 " MiB",
                     PVC03V_RAM_SIZE / MiB);
        exit(1);
    }

    if (machine->smp.cpus < 1 || machine->smp.cpus > PVC03V_NUM_CPUS) {
        error_report("pvc03v: unsupported CPU count %d", machine->smp.cpus);
        exit(1);
    }
    s->num_cpus = machine->smp.cpus;
    s->boot_loader1 = getenv("PVC03V_BOOT") &&
                      !strcmp(getenv("PVC03V_BOOT"), "loader1");
    s->demo_mode = getenv("PVC03V_DEMO") &&
                   strcmp(getenv("PVC03V_DEMO"), "0");

    /* ---- CPU complex ------------------------------------------------ */
    for (i = 0; i < s->num_cpus; i++) {
        object_initialize_child(OBJECT(machine), "cpu[*]", &s->cpus[i],
                                ARM_CPU_TYPE_NAME("cortex-a7"));
        qdev_realize(DEVICE(&s->cpus[i]), NULL, &error_fatal);
    }

    /* ---- RAM -------------------------------------------------------- */
    memory_region_add_subregion(sysmem, PVC03V_RAM_BASE, machine->ram);

    /* The SoC exposes 2 GiB of DDR (firmware map table 0x06FF11B0):
     *   Bank 0 (1 GiB): uncached 0x80000000..0xBFFFFFFF, cached 0x00000000..0x3FFFFFFF
     *   Bank 1 (1 GiB): uncached 0xC0000000..0xFFFFFFFF, physical 0x40000000..0x7FFFFFFF
     *
     * The second row's low/cached field is 0x0000dead: 0x40000000..0x7FFFFFFF
     * is not a DRAM alias on the real SoC.  The original loader page table
     * identity-maps that range, but the memory decoder does not populate it;
     * the firmware's conversion table 0x06FF11B0 only maps Bank 1 at
     * 0xC0000000.  Keep this range free of RAM so an errant access faults
     * instead of silently folding onto Bank 1.  PVC03V_BANK1_LOW_ALIAS=1
     * restores the old bring-up alias for comparison only. */
    memory_region_init_alias(&s->low_alias, NULL, "pvc03v.low_alias",
                             machine->ram, 0, 0x40000000);
    memory_region_add_subregion(sysmem, 0, &s->low_alias);

    if (getenv("PVC03V_BANK1_LOW_ALIAS") != NULL &&
        strcmp(getenv("PVC03V_BANK1_LOW_ALIAS"), "0") != 0) {
        memory_region_init_alias(&s->bank1_low_alias, NULL,
                                 "pvc03v.bank1_low", machine->ram,
                                 0x40000000, 0x30000000);
        memory_region_add_subregion(sysmem, 0x40000000,
                                    &s->bank1_low_alias);
    }

    memory_region_init_ram(&s->low_ram, NULL, "pvc03v.lowram",
                           PVC03V_LOW_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_LOW_RAM_BASE, &s->low_ram);

    memory_region_init_ram(&s->sram, NULL, "pvc03v.sram",
                           PVC03V_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_SRAM_BASE, &s->sram);

    /* Bring-up shim: see pvc03v_sram_helper_ops. */
    if (getenv("PVC03V_SRAM_HELPER_STUB") == NULL ||
        strcmp(getenv("PVC03V_SRAM_HELPER_STUB"), "0") != 0) {
        memory_region_init_io(&s->sram_helper, NULL,
                              &pvc03v_sram_helper_ops, s,
                              "pvc03v.sram_helper", 20);
        memory_region_add_subregion_overlap(sysmem, 0x70028000,
                                            &s->sram_helper, 2);
    }

    /* Boot window alias: loader1 remaps the low VA window onto
     * SRAM+0x28000 so it can execute the loader2 header.  It is disabled
     * until the firmware writes 0x102 to 0x7c148000. */
    memory_region_init_alias(&s->sram_window, NULL, "pvc03v.sram_window",
                             &s->sram, 0x28000, 0x18000);
    memory_region_add_subregion_overlap(sysmem, 0, &s->sram_window, 1);
    memory_region_set_enabled(&s->sram_window, false);

    /* NAND backing store (physical page layout, 2112 bytes/page). */
    memory_region_init_ram(&s->nand_flash, NULL, "pvc03v.nand_flash",
                           PVC03V_NAND_FLASH_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_NAND_FLASH_BASE,
                                &s->nand_flash);
    memset(memory_region_get_ram_ptr(&s->nand_flash), 0xff,
           PVC03V_NAND_FLASH_SIZE);
    if (getenv("PVC03V_FLASH")) {
        ssize_t n = load_image_targphys(getenv("PVC03V_FLASH"),
                                        PVC03V_NAND_FLASH_BASE,
                                        PVC03V_NAND_FLASH_SIZE);
        if (n < 0) {
            error_report("pvc03v: could not load NAND image '%s'",
                         getenv("PVC03V_FLASH"));
            exit(1);
        }
        s->nand_flash_len = n;
    } else {
        /* No image file: trust the whole backing window (e.g. filled
         * through other loader devices). */
        s->nand_flash_len = PVC03V_NAND_FLASH_SIZE;
    }
    if (getenv("PVC03V_NAND_EXTEND") &&
        strcmp(getenv("PVC03V_NAND_EXTEND"), "0") != 0) {
        s->nand_flash_len = PVC03V_NAND_FLASH_SIZE;
    }

    s->nand_writable = getenv("PVC03V_FLASH_ALLOW_WRITE") != NULL &&
                       strcmp(getenv("PVC03V_FLASH_ALLOW_WRITE"), "0") != 0;
    s->nand_save_path = getenv("PVC03V_FLASH_SAVE");
    if (s->nand_save_path && s->nand_save_path[0]) {
        if (pvc03v_nand_same_file(s->nand_save_path,
                                  getenv("PVC03V_FLASH"))) {
            error_report("pvc03v: refusing to save over NAND input image '%s'",
                         s->nand_save_path);
            exit(1);
        }
        if (!s->nand_writable) {
            error_report("pvc03v: PVC03V_FLASH_SAVE requires "
                         "PVC03V_FLASH_ALLOW_WRITE=1");
            exit(1);
        }
        s->nand_save_notifier.notify = pvc03v_nand_save_notify;
        qemu_add_exit_notifier(&s->nand_save_notifier);
    }

    /* Media/DSP microcode window (see PVC03V_MEDIA_RAM_BASE).  The
     * stage-job builder copies two blobs from program data into
     * 0x7B000000..0x7B030000; this RAM sits immediately below the
     * CEVA-XM4 / loader2 SRAM at 0x7B100000. */
    memory_region_init_ram(&s->media_ram, NULL, "pvc03v.media_ram",
                           PVC03V_MEDIA_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_MEDIA_RAM_BASE,
                                &s->media_ram);
    if (!getenv("PVC03V_DSP_HS_STUB") ||
        strcmp(getenv("PVC03V_DSP_HS_STUB"), "0") != 0) {
        memory_region_init_io(&s->media_dsp_hs, NULL,
                              &pvc03v_media_dsp_hs_ops, s,
                              "pvc03v.media_dsp_hs", 0x20);
        memory_region_add_subregion_overlap(sysmem, 0x7B004000ULL,
                                            &s->media_dsp_hs, 1);
        memory_region_init_io(&s->media_dsp1_hs, NULL,
                              &pvc03v_media_dsp1_hs_ops, s,
                              "pvc03v.media_dsp1_hs", 0x10);
        memory_region_add_subregion_overlap(sysmem, 0x7B044200ULL,
                                            &s->media_dsp1_hs, 1);
    }

    /* On-chip CEVA-XM4 DMEM/PMEM SRAM (320 KiB @ 0x7B100000, used by loader2
     * at cold boot) and Sony IMX410 CMOS sensor bus window (64 KiB @ 0x7B190000).
     * Strictly isolated from Bank-0 DDR (+0x0B000000) so sensor register writes
     * never corrupt 05_postboot1 .data! */
    memory_region_init_ram(&s->xm4_sram, NULL, "pvc03v.xm4_sram",
                           PVC03V_XM4_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_XM4_SRAM_BASE, &s->xm4_sram);
    memory_region_init_ram(&s->imx410_bus, NULL, "pvc03v.imx410_bus",
                           PVC03V_IMX410_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_IMX410_BASE, &s->imx410_bus);

    memory_region_init_io(&s->sysctl_ddr, NULL, &pvc03v_ddr_ops, s,
                          "pvc03v.ddr_handshake", 4);
    memory_region_add_subregion_overlap(sysmem, PVC03V_DDR_HANDSHAKE,
                                        &s->sysctl_ddr, 1);

    memory_region_init_io(&s->bootwin, NULL, &pvc03v_bootwin_ops, s,
                          "pvc03v.bootwin", 4);
    memory_region_add_subregion_overlap(sysmem, PVC03V_BOOTWIN_BASE,
                                        &s->bootwin, 1);

    memory_region_init_io(&s->ddr_phy, NULL, &pvc03v_ddr_phy_ops, s,
                          "pvc03v.ddr_phy", PVC03V_DDR_PHY_SIZE);
    memory_region_add_subregion_overlap(sysmem, PVC03V_DDR_PHY_BASE,
                                        &s->ddr_phy, 1);

    memory_region_init_ram(&s->sysctl, NULL, "pvc03v.sysctl",
                           PVC03V_SYSCTL_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_SYSCTL_BASE, &s->sysctl);

    s->audio_path = getenv("PVC03V_AUDIO_CAPTURE");
    s->audio_trace = getenv("PVC03V_AUDIO_TRACE") != NULL;
    if ((s->audio_path && s->audio_path[0]) || s->audio_trace) {
        memory_region_init_io(&s->audio_cap, NULL, &pvc03v_audio_cap_ops, s,
                              "pvc03v.audio_cap", PVC03V_AUDIO_SIZE);
        memory_region_add_subregion_overlap(sysmem, PVC03V_AUDIO_BASE,
                                            &s->audio_cap, 2);
    }

    /* Bring-up: stage-completion bits (see pvc03v_stage_status_read). */
    if (getenv("PVC03V_STAGE_STATUS_STUB") == NULL ||
        strcmp(getenv("PVC03V_STAGE_STATUS_STUB"), "0") != 0) {
        memory_region_init_io(&s->stage_status, NULL,
                              &pvc03v_stage_status_ops, s,
                              "pvc03v.stage_status", 0x140);
        memory_region_add_subregion_overlap(sysmem, PVC03V_STAGE_STATUS_ADDR,
                                            &s->stage_status, 2);
    }

    /* Bring-up: channel abort shim (see pvc03v_chan_ctl_write). */
    if (getenv("PVC03V_CHAN_STUB") == NULL ||
        strcmp(getenv("PVC03V_CHAN_STUB"), "0") != 0) {
        int ch;

        for (ch = 0; ch < PVC03V_CHAN_COUNT; ch++) {
            s->chan_ctl_ctx[ch].s = s;
            s->chan_ctl_ctx[ch].ch = ch;
            memory_region_init_io(&s->chan_ctl[ch], NULL,
                                  &pvc03v_chan_ctl_ops,
                                  &s->chan_ctl_ctx[ch],
                                  "pvc03v.chan_ctl", 0x10);
            memory_region_add_subregion_overlap(sysmem,
                PVC03V_UART_BASE + ch * PVC03V_UART_STRIDE + 0x30,
                &s->chan_ctl[ch], 2);
        }
    }

    memory_region_init_ram(&s->periph, NULL, "pvc03v.periph",
                           PVC03V_PERIPH_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, PVC03V_PERIPH_BASE, &s->periph);

    memory_region_init_io(&s->nand_dma_ipc, NULL, &pvc03v_nand_dma_ipc_ops, s,
                          "pvc03v.nand_dma_ipc", 0x10);
    memory_region_add_subregion_overlap(sysmem, 0x7F000D00ULL,
                                        &s->nand_dma_ipc, 1);

    memory_region_init_io(&s->pwr_gpio, NULL, &pvc03v_pwr_gpio_ops, s,
                          "pvc03v.pwr_gpio", 4);
    memory_region_add_subregion_overlap(sysmem, 0x7F081000ULL,
                                        &s->pwr_gpio, 1);

    /* Hardware ADC blocks (0x7F030000, 0x7F031000, 0x7F032000) and
     * active-low GPIO button input pads.  Default enabled; PVC03V_HW_INPUT=0
     * disables. */
    if (getenv("PVC03V_HW_INPUT") == NULL ||
        strcmp(getenv("PVC03V_HW_INPUT"), "0") != 0) {
        static const struct {
            hwaddr addr;
            uint32_t mask;
            bool active_high;
            const char *name;
        } btn_pads[PVC03V_BTN_GPIO_COUNT] = {
            /* Verified real DC-S5 hardware GPIO -> raw -> cooked mapping:
             *   0x7F082814 (active-low,  raw 0x08000) -> MENU/SET (KEY_CENTER)
             *   0x7F080050 (active-low,  raw 0x00400) -> PLAY
             *   0x7F08106C (active-low,  raw 0x00800) -> Q_MENU
             *   0x7F08103C (active-high, raw 0x00001) -> SHUTTER_HALF
             *   0x7F081038 (active-low,  raw 0x00002) -> SHUTTER_FULL
             *   0x7F080420 (active-low,  raw 0x02000) -> AF-ON
             *   0x7F08101C (active-low,  raw 0x00080) -> KEY_ISO
             *   0x7F081018 (active-low,  raw 0x00100) -> KEY_FUNCTION_5
             *   0x7F082C3C (active-low,  raw 0x80000) -> KEY_FUNCTION_1
             *   0x7F08104C (idle pull-up) */
            { 0x7F080050ULL, 0x00000080u, false, "pvc03v.gpio_play" },
            { 0x7F08106CULL, 0x00004000u, false, "pvc03v.gpio_qmenu" },
            { 0x7F082814ULL, 0x00000020u, false, "pvc03v.gpio_center" },
            { 0x7F08103CULL, 0x00000100u, true,  "pvc03v.gpio_shalf" },
            { 0x7F081038ULL, 0x00000200u, false, "pvc03v.gpio_sfull" },
            { 0x7F080420ULL, 0x00000400u, false, "pvc03v.gpio_afon" },
            { 0x7F08101CULL, 0x01000000u, false, "pvc03v.gpio_iso" },
            { 0x7F081018ULL, 0x00800000u, false, "pvc03v.gpio_fn5" },
            { 0x7F082C3CULL, 0x00100000u, false, "pvc03v.gpio_fn1" },
            { 0x7F08104CULL, 0x00000000u, false, "pvc03v.gpio_sw4c" },
        };
        int b;

        for (b = 0; b < 3; b++) {
            char name[32];
            s->adc_ctx[b].s = s;
            s->adc_ctx[b].block = b;
            snprintf(name, sizeof(name), "pvc03v.adc%d", b);
            memory_region_init_io(&s->adc_mr[b], NULL, &pvc03v_adc_ops,
                                  &s->adc_ctx[b], name, 0x100);
            memory_region_add_subregion_overlap(sysmem,
                                                0x7F030000ULL + b * 0x1000ULL,
                                                &s->adc_mr[b], 2);
        }
        for (b = 0; b < PVC03V_BTN_GPIO_COUNT; b++) {
            s->btn_gpio_ctx[b].s = s;
            s->btn_gpio_ctx[b].addr = btn_pads[b].addr;
            s->btn_gpio_ctx[b].key_mask = btn_pads[b].mask;
            s->btn_gpio_ctx[b].active_high = btn_pads[b].active_high;
            memory_region_init_io(&s->btn_gpio_mr[b], NULL,
                                  &pvc03v_btn_gpio_ops, &s->btn_gpio_ctx[b],
                                  btn_pads[b].name, 4);
            memory_region_add_subregion_overlap(sysmem, btn_pads[b].addr,
                                                &s->btn_gpio_mr[b], 2);
        }
    }

    memory_region_init_io(&s->tick, NULL, &pvc03v_tick_ops, s,
                          "pvc03v.tick", 0x1000);
    memory_region_add_subregion(sysmem, PVC03V_TICK_BASE, &s->tick);

    {
        const char *ssp_fwuart = getenv("PVC03V_SSP_FWUART");
        const char *ssp_pl022 = getenv("PVC03V_SSP_PL022");
        bool use_fwuart =
            (ssp_fwuart && strcmp(ssp_fwuart, "0") != 0) ||
            (ssp_pl022 && strcmp(ssp_pl022, "0") == 0);

        if (!use_fwuart) {
            /* Seven PL022-compatible SSP channels.  The original loader's
             * putc/getc engine uses the PL022 register layout (CR1/DR/SR);
             * use the real controller model instead of the bring-up
             * byte-latch.  Channel 3 gets the reconstructed
             * RTC/backup-register peer; the other channels remain on an
             * open bus. */
            for (i = 0; i < PVC03V_FWUART_COUNT; i++) {
                DeviceState *dev = qdev_new(TYPE_PL022);
                DeviceState *peer;

                s->pl022[i] = dev;
                sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
                sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0,
                                PVC03V_FWUART_BASE +
                                i * PVC03V_FWUART_STRIDE);
                if (i == 3) {
                    peer = qdev_new(TYPE_PVC03V_RTC_PEER);
                    ssi_realize_and_unref(peer, PL022(dev)->ssi,
                                          &error_fatal);
                    s->rtc_peer = peer;
                }
            }
            memory_region_init_io(&s->spi_cs_bridge, NULL,
                                  &pvc03v_spi_cs_ops, s,
                                  "pvc03v.spi_cs", 4);
            memory_region_add_subregion_overlap(sysmem, 0x7F081C0CULL,
                                                &s->spi_cs_bridge, 2);
        } else {
            memory_region_init_io(&s->fwuart, NULL, &pvc03v_fwuart_ops, s,
                                  "pvc03v.fwuart",
                                  PVC03V_FWUART_COUNT *
                                  PVC03V_FWUART_STRIDE);
            memory_region_add_subregion(sysmem, PVC03V_FWUART_BASE,
                                        &s->fwuart);
        }
    }

    /* ---- GIC -------------------------------------------------------- */
    s->gic = qdev_new(TYPE_ARM_GIC);
    qdev_prop_set_uint32(s->gic, "num-cpu", s->num_cpus);
    qdev_prop_set_uint32(s->gic, "num-irq", PVC03V_GIC_NUM_IRQ);
    qdev_prop_set_uint32(s->gic, "revision", 2);
    qdev_prop_set_bit(s->gic, "has-security-extensions", false);
    qdev_prop_set_bit(s->gic, "has-virtualization-extensions", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->gic), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), 0, PVC03V_GIC_DIST);

    /*
     * Per-core GICC windows.  Window 0 is the real banked region (its
     * accesses come from core 0).  Windows 1..3 are proxies that borrow
     * the matching vCPU identity so cross-core writes (the firmware uses
     * fixed bases, e.g. 0x7001A000 for core 3) always reach that core's
     * bank instead of the caller's.
     */
    {
        MemoryRegion *cpuif = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->gic), 1);
        hwaddr cpuif_size = memory_region_size(cpuif);

        memory_region_init_alias(&s->gic_cpu_win[0], NULL, "gic_cpu_alias0",
                                 cpuif, 0, cpuif_size);
        memory_region_add_subregion(sysmem, PVC03V_GIC_CPUIF,
                                    &s->gic_cpu_win[0]);

        for (i = 1; i < s->num_cpus; i++) {
            s->gic_cpu_win_ctx[i].s = s;
            s->gic_cpu_win_ctx[i].cpu = i;
            memory_region_init_io(&s->gic_cpu_win[i], NULL,
                                  &pvc03v_gic_cpu_win_ops,
                                  &s->gic_cpu_win_ctx[i],
                                  "gic_cpu_window", cpuif_size);
            memory_region_add_subregion(sysmem,
                    PVC03V_GIC_CPUIF + i * PVC03V_GIC_CPU_STRIDE,
                    &s->gic_cpu_win[i]);
        }
    }

    /*
     * The firmware addresses the distributor's SGI registers per core:
     * SGIR at 0x70001F00 + MPIDR*0x8000 and SPENDSGIR at
     * 0x70001F10 + MPIDR*0x8000 (see program.bin 0x68e7f0c and the
     * low-RAM secondary-core idle loop at 0x2d8).  This SoC therefore
     * aliases the whole 4 KiB distributor block once per core, in the
     * same 0x8000 stride as the CPU interfaces.  Without the aliases,
     * IPIs and SGI acknowledgements issued by cores 1..3 land in SRAM
     * and the cross-core scheduler never sees them.
     */
    {
        MemoryRegion *dist = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->gic), 0);
        static MemoryRegion dist_alias[PVC03V_NUM_CPUS];

        for (i = 1; i < s->num_cpus; i++) {
            memory_region_init_alias(&dist_alias[i], NULL, "gic_dist_alias",
                                     dist, 0, memory_region_size(dist));
            memory_region_add_subregion(sysmem,
                    PVC03V_GIC_DIST + i * PVC03V_GIC_CPU_STRIDE,
                    &dist_alias[i]);
        }
    }

    for (i = 0; i < s->num_cpus; i++) {
        int ppibase = (PVC03V_GIC_NUM_IRQ - 32) + i * 32 + 16;

        sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), i,
                           qdev_get_gpio_in(DEVICE(&s->cpus[i]), ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), i + s->num_cpus,
                           qdev_get_gpio_in(DEVICE(&s->cpus[i]), ARM_CPU_FIQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), i + 2 * s->num_cpus,
                           qdev_get_gpio_in(DEVICE(&s->cpus[i]), ARM_CPU_VIRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), i + 3 * s->num_cpus,
                           qdev_get_gpio_in(DEVICE(&s->cpus[i]), ARM_CPU_VFIQ));

        /* CPU generic timer PPIs: physical 30, virtual 27, hyp 26, sec 29. */
        qdev_connect_gpio_out(DEVICE(&s->cpus[i]), GTIMER_PHYS,
                              qdev_get_gpio_in(s->gic, ppibase + 14));
        qdev_connect_gpio_out(DEVICE(&s->cpus[i]), GTIMER_VIRT,
                              qdev_get_gpio_in(s->gic, ppibase + 11));
        qdev_connect_gpio_out(DEVICE(&s->cpus[i]), GTIMER_HYP,
                              qdev_get_gpio_in(s->gic, ppibase + 10));
        qdev_connect_gpio_out(DEVICE(&s->cpus[i]), GTIMER_SEC,
                              qdev_get_gpio_in(s->gic, ppibase + 13));
    }

    /* ---- OSD scanout ------------------------------------------------ */
    s->ram_ptr = memory_region_get_ram_ptr(machine->ram);
    s->osd_ptr = s->ram_ptr + PVC03V_OSD_RAM_OFFSET;
    /*
     * Bring-up diagnostic (PVC03V_OSD_SENTINEL=1, default off): pre-fill
     * the OSD plane with a sentinel so a run can tell "guest never
     * touched the plane" (pattern intact) from "guest cleared/drew it"
     * (pattern changed).  Purely a host-side observation aid; the guest
     * sees the same RAM it would otherwise see.
     */
    s->liveview_pattern = getenv("PVC03V_LIVEVIEW_TEST_PATTERN") != NULL &&
                          strcmp(getenv("PVC03V_LIVEVIEW_TEST_PATTERN"),
                                 "0") != 0;

    if (getenv("PVC03V_OSD_SENTINEL") != NULL &&
        strcmp(getenv("PVC03V_OSD_SENTINEL"), "0") != 0) {
        memset(s->osd_ptr, 0xa5, (size_t)PVC03V_OSD_STRIDE * 720);
        memset(s->osd_ptr + 0x300000, 0x5a, (size_t)PVC03V_OSD_STRIDE * 720);
    }
    s->osd_con = graphic_console_init(NULL, 0, &pvc03v_gfx_ops, s);
    {
        DisplaySurface *surface =
            qemu_create_displaysurface(PVC03V_OSD_WIDTH, 720);
        dpy_gfx_replace_surface(s->osd_con, surface);
    }
    s->osd_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                pvc03v_osd_timer, s);
    timer_mod(s->osd_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);

    /* Bring-up shim (see pvc03v_sched_tickle): periodic SGI-0 heartbeat.
     * The first arm is deliberately LATE: during boot and the RTOS's
     * per-core bring-up a spurious SGI is poison (cores vector before
     * their stacks/GICC/scheduler cells are ready, and a pended SGI
     * fires the moment a GICC enables).  By +30 s of virtual time the
     * four-core scheduler is fully live and the firmware itself is
     * issuing SGI-0 reschedule IPIs, so a duplicate is always handled
     * benignly by the IRQ exit path. */
    if (getenv("PVC03V_RTOS_TICKLE") == NULL ||
        strcmp(getenv("PVC03V_RTOS_TICKLE"), "0") != 0) {
        s->sched_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                      pvc03v_sched_tickle, s);
        timer_mod(s->sched_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  ((getenv("PVC03V_TICKLE_11C") != NULL &&
                    strcmp(getenv("PVC03V_TICKLE_11C"), "0") != 0)
                   ? 1000 : 30000));
    }

    /* Bring-up: resource-service completion (see pvc03v_res_service_stub). */
    if (getenv("PVC03V_RES_SVC_STUB") == NULL ||
        strcmp(getenv("PVC03V_RES_SVC_STUB"), "0") != 0) {
        s->res_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                    pvc03v_res_service_stub, s);
        timer_mod(s->res_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
    }

    /* Bring-up: LCD VD event-state shim (see pvc03v_lcd_vd_shim).
     * Default enabled; PVC03V_LCD_VD_SHIM=0 disables it. */
    if (getenv("PVC03V_LCD_VD_SHIM") == NULL ||
        strcmp(getenv("PVC03V_LCD_VD_SHIM"), "0") != 0) {
        s->lcd_vd_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                       pvc03v_lcd_vd_shim, s);
        timer_mod(s->lcd_vd_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2000);
    }

    /* Bring-up experiment: official factory OSD self-test
     * (see pvc03v_osd_selftest).  Default off. */
    if (getenv("PVC03V_OSD_SELFTEST") != NULL &&
        strcmp(getenv("PVC03V_OSD_SELFTEST"), "0") != 0) {
        s->osd_selftest_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                             pvc03v_osd_selftest, s);
        timer_mod(s->osd_selftest_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2000);
    }

    /* Bring-up: periodic SGI-14 tick source (see pvc03v_tick_sgi14). */
    if (getenv("PVC03V_TICK_SGI14") != NULL &&
        strcmp(getenv("PVC03V_TICK_SGI14"), "0") != 0) {
        s->tick_sgi_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                         pvc03v_tick_sgi14, s);
        timer_mod(s->tick_sgi_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
    }

    /* ---- virtual control panel -------------------------------------- */
    {
        const char *e;

        e = getenv("PVC03V_DRIVE_DIAL");
        s->ctl_drive_dial = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
        e = getenv("PVC03V_MODE_DIAL");
        s->ctl_mode_dial = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
        e = getenv("PVC03V_BATTERY_ADC");
        s->ctl_battery = e ? (uint32_t)strtoul(e, NULL, 0) : 0x380;
        e = getenv("PVC03V_AUX_ADC");
        s->ctl_aux = e ? (uint32_t)strtoul(e, NULL, 0) : 0x3ff;
        s->ctl_flags = 0;
    }
    memory_region_init_io(&s->ctl, NULL, &pvc03v_ctl_ops, s,
                          "pvc03v.ctl", PVC03V_CTL_SIZE);
    memory_region_add_subregion_overlap(sysmem, PVC03V_CTL_BASE,
                                        &s->ctl, 1);

    /* ---- virtual key controller ------------------------------------- */
    memory_region_init_io(&s->key, NULL, &pvc03v_key_ops, s,
                          "pvc03v.key", 0x1000);
    memory_region_add_subregion_overlap(sysmem, PVC03V_KEY_BASE,
                                        &s->key, 1);
    s->key_irq = qdev_get_gpio_in(s->gic, PVC03V_IRQ_KEY);
    s->key_trace = (getenv("PVC03V_KEY_TRACE") != NULL &&
                    strcmp(getenv("PVC03V_KEY_TRACE"), "0") != 0);

    /* ---- out-of-band service chardev (opt-in) ----------------------- */
    if (getenv("PVC03V_SVC") != NULL &&
        strcmp(getenv("PVC03V_SVC"), "0") != 0) {
        pvc03v_svc_init(s);
    }

    /* ---- DMP SMAPH-H OpenVG/2D GPU at 0x7C168000 -------------------- */
    if (getenv("PVC03V_DMP_GPU") == NULL ||
        strcmp(getenv("PVC03V_DMP_GPU"), "0") != 0) {
        s->dmp_trace = (getenv("PVC03V_DMP_TRACE") != NULL &&
                        strcmp(getenv("PVC03V_DMP_TRACE"), "0") != 0);
        s->dmp_irq_render = qdev_get_gpio_in(s->gic, PVC03V_IRQ_DMP_RENDER);
        s->dmp_irq_surf = qdev_get_gpio_in(s->gic, PVC03V_IRQ_DMP_SURF);
        s->dmp_irq_blt = qdev_get_gpio_in(s->gic, PVC03V_IRQ_DMP_BLT);
        s->dmp_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                    pvc03v_dmp_complete, s);
        memory_region_init_io(&s->dmp_gpu, NULL, &pvc03v_dmp_ops, s,
                              "pvc03v.dmp_gpu", PVC03V_DMP_SIZE);
        memory_region_add_subregion_overlap(sysmem, PVC03V_DMP_BASE,
                                            &s->dmp_gpu, 2);
    }

    /* ---- AVIO display VD IRQs (230, 232) & sensor/IPU VD (192, 193) - */
    {
        bool en_avio = (getenv("PVC03V_VD_IRQ") == NULL ||
                        strcmp(getenv("PVC03V_VD_IRQ"), "0") != 0);
        bool en_sensor = (getenv("PVC03V_SENSOR_VD_IRQ") == NULL ||
                          strcmp(getenv("PVC03V_SENSOR_VD_IRQ"), "0") != 0);
        if (en_avio) {
            s->vd_start_irq = qdev_get_gpio_in(s->gic, PVC03V_IRQ_AVIO_VD_START);
            s->vd_irq_0 = qdev_get_gpio_in(s->gic, PVC03V_IRQ_AVIO_VD0);
            s->vd_irq_0_end = qdev_get_gpio_in(s->gic, PVC03V_IRQ_AVIO_VD0_END);
            s->vd_irq_1 = qdev_get_gpio_in(s->gic, PVC03V_IRQ_AVIO_VD1);
            s->vd_irq_1_end = qdev_get_gpio_in(s->gic, PVC03V_IRQ_AVIO_VD1_END);
        }
        if (en_sensor) {
            s->sensor_vd0_irq = qdev_get_gpio_in(s->gic, PVC03V_IRQ_SENSOR_VD0);
            s->sensor_vd1_irq = qdev_get_gpio_in(s->gic, PVC03V_IRQ_SENSOR_VD1);
        }
        if (en_avio || en_sensor) {
            s->vd_irq_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                           pvc03v_vd_irq_tick, s);
            s->vd_irq_lower_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                                 pvc03v_vd_irq_lower, s);
            timer_mod(s->vd_irq_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2000);
        }
    }
    s->key_handler = qemu_input_handler_register(NULL,
                                                 &pvc03v_key_handler);
    qemu_input_handler_activate(s->key_handler);

    /* ---- SP804 timers (13 dual-timer blocks = 26 channels at 0x7f020000)
     * Firmware board table 0x06FF2A50 + SP804 IRQ map 0x06FF2B20 (0x06FF1240 is
     * SGI + 24x GPIO EXTI 400..423):
     *   ch = 0..25 -> base 0x7F020000 + (ch/2)*0x1000 + (ch%2)*0x20
     *   GIC INTID  = 36 + ch (SPI 4..29), one independent IRQ per sub-timer.
     * Instantiate one TYPE_SP804 per channel and alias its timer-0 window
     * (offset 0x00..0x1F) so both sub-timers in each block get independent
     * GIC lines without modifying QEMU's core arm_timer.c. --------------- */
    for (i = 0; i < PVC03V_SP804_CHANNELS; i++) {
        DeviceState *dev = qdev_new(TYPE_SP804);
        SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
        hwaddr base = PVC03V_SP804_BASE +
                      (i / 2) * PVC03V_SP804_STRIDE +
                      (i % 2) * 0x20;
        char name[32];

        qdev_prop_set_uint32(dev, "freq0", 1000000);
        qdev_prop_set_uint32(dev, "freq1", 1000000);
        /* Original startup code rearms one-shot stages with a LOAD-only
         * write; enable the documented SP804 retrigger.  PVC03V_SP804_27MHZ=1
         * selects the original 27 MHz timer input for A/B comparison. */
        qdev_prop_set_bit(dev, "load-rearms-oneshot", true);
        if (getenv("PVC03V_SP804_27MHZ") != NULL &&
            strcmp(getenv("PVC03V_SP804_27MHZ"), "0") != 0) {
            qdev_prop_set_uint32(dev, "freq0", 27000000);
            qdev_prop_set_uint32(dev, "freq1", 27000000);
        }
        sysbus_realize_and_unref(sbd, &error_fatal);
        snprintf(name, sizeof(name), "pvc03v.sp804[%d]", i);
        memory_region_init_alias(&s->sp804_win[i], NULL, name,
                                 sysbus_mmio_get_region(sbd, 0), 0, 0x20);
        memory_region_add_subregion_overlap(sysmem, base,
                                            &s->sp804_win[i], 1);
        /* The SoC routes each PrimeCell timer output through a pulse
         * shaper (see PVC03VTimerPulse); the RTOS tick ISR (ch 0, INTID 36)
         * does not clear SP804 TimerXIntClr, so a plain level connection
         * yields only one interrupt.  PVC03V_TIMER_PULSE=0 disables. */
        s->sp804_pulse[i].out =
            qdev_get_gpio_in(s->gic, PVC03V_IRQ_SP804 + i - 32);
        s->sp804_pulse[i].lower =
            timer_new_ns(QEMU_CLOCK_VIRTUAL, pvc03v_sp804_pulse_lower,
                         &s->sp804_pulse[i]);
        if (getenv("PVC03V_TIMER_PULSE") == NULL ||
            strcmp(getenv("PVC03V_TIMER_PULSE"), "0") != 0) {
            sysbus_connect_irq(sbd, 0,
                               qemu_allocate_irq(pvc03v_sp804_pulse,
                                                 &s->sp804_pulse[i], 0));
        } else {
            sysbus_connect_irq(sbd, 0, s->sp804_pulse[i].out);
        }
        s->timer[i] = dev;
    }

    /* ---- PL011 UARTs ------------------------------------------------ */
    serial_mm_init(sysmem, PVC03V_UART_BASE + 0 * PVC03V_UART_STRIDE, 2,
                   qdev_get_gpio_in(s->gic, PVC03V_IRQ_UART0),
                   115200, serial_hd(0), DEVICE_NATIVE_ENDIAN);
    serial_mm_init(sysmem, PVC03V_UART_BASE + 1 * PVC03V_UART_STRIDE, 2,
                   qdev_get_gpio_in(s->gic, PVC03V_IRQ_UART1),
                   115200, serial_hd(1), DEVICE_NATIVE_ENDIAN);
    serial_mm_init(sysmem, PVC03V_UART_BASE + 2 * PVC03V_UART_STRIDE, 2,
                   qdev_get_gpio_in(s->gic, PVC03V_IRQ_UART2),
                   115200, serial_hd(2), DEVICE_NATIVE_ENDIAN);
    serial_mm_init(sysmem, PVC03V_UART_BASE + 3 * PVC03V_UART_STRIDE, 2,
                   qdev_get_gpio_in(s->gic, PVC03V_IRQ_UART3),
                   115200, serial_hd(3), DEVICE_NATIVE_ENDIAN);
    serial_mm_init(sysmem, PVC03V_UART_BASE + 4 * PVC03V_UART_STRIDE, 2,
                   qdev_get_gpio_in(s->gic, PVC03V_IRQ_UART4),
                   115200, serial_hd(4), DEVICE_NATIVE_ENDIAN);

    /* ---- I2C controller error profile (0x7F058000, 5 buses) -------- */
    for (i = 0; i < PVC03V_I2C_COUNT; i++) {
        PVC03VI2cCtx *bus = &s->i2c_ctx[i];
        char name[32];

        bus->s = s;
        bus->index = i;
        bus->irq = qdev_get_gpio_in(s->gic,
                                    PVC03V_IRQ_I2C + i - 32);
        snprintf(name, sizeof(name), "pvc03v.i2c[%d]", i);
        memory_region_init_io(&s->i2c_mr[i], NULL, &pvc03v_i2c_ops, bus,
                              name, PVC03V_I2C_STRIDE);
        memory_region_add_subregion_overlap(sysmem,
                                            PVC03V_I2C_BASE +
                                            i * PVC03V_I2C_STRIDE,
                                            &s->i2c_mr[i], 2);
    }

    /* ---- NAND controller ------------------------------------------- */
    /* Placeholder until the loader1 NAND protocol is modeled.  The range
     * is kept writable so probe code sees stable values. */
    memory_region_init_io(&s->nand, NULL, &pvc03v_nand_ops, s,
                          "pvc03v.nand", 0x1000);
    memory_region_add_subregion(sysmem, 0x70021000, &s->nand);

    /* ---- Unmodeled platform blocks --------------------------------- */
    pvc03v_unimp(machine, "pvc03v.gpio", 0x7F039000, 0x1000);

    /* ---- System controller at 0x7F038000 ---------------------------- */
    /* Minimal bring-up model: stores writes for read-back, reports the
     * version/config fields Linux pvc_init_early expects (+0x78=0xf,
     * +0x7c=3) and PLL-ready at +0x32c bit 9. */
    memory_region_init_io(&s->syscon, NULL, &pvc03v_syscon_ops, s,
                          "pvc03v.syscon", 0x1000);
    memory_region_add_subregion(sysmem, 0x7F038000, &s->syscon);

    /* ---- Kernel / boot image --------------------------------------- */
    if (machine->kernel_filename) {
        hwaddr entry = s->boot_loader1 ? 0 : PVC03V_RAM_BASE;
        hwaddr limit = s->boot_loader1 ? PVC03V_LOW_RAM_SIZE
                                       : machine->ram_size;
        ssize_t size;

        size = load_image_targphys(machine->kernel_filename, entry, limit);
        if (size < 0) {
            error_report("pvc03v: could not load kernel '%s'",
                         machine->kernel_filename);
            exit(1);
        }
        s->kernel_loaded = true;
    }
    /* Keep this after all RAM/window setup so later init steps cannot
     * overwrite the boot-ROM program image. */
    pvc03v_nand_preload_program(s);
    if (s->kernel_loaded || s->demo_mode) {
        qemu_register_reset(pvc03v_reset, s);
        /* set_pc for the initial (pre-reset) boot too */
        pvc03v_reset(s);
    }

    if (machine->ram_size < 512 * MiB) {
        error_report("pvc03v: insufficient RAM");
        exit(1);
    }
}

static void pvc03v_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Panasonic LUMIX DC-S5 (pvc03v)";
    mc->init = pvc03v_init;
    mc->default_cpus = PVC03V_NUM_CPUS;
    mc->min_cpus = 1;
    mc->max_cpus = PVC03V_NUM_CPUS;
    mc->default_ram_size = PVC03V_RAM_SIZE;
    mc->default_ram_id = "pvc03v.ram";
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
}

static const TypeInfo pvc03v_machine_info = {
    .name = TYPE_PVC03V_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(PVC03VState),
    .class_init = pvc03v_machine_class_init,
};

static void pvc03v_machine_register_types(void)
{
    type_register_static(&pvc03v_machine_info);
}

type_init(pvc03v_machine_register_types)
