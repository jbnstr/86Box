/*
 * 86Box    Paradise PVC4 on the Commodore PC 10/20-III motherboard.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/timer.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/lpt.h>
#include <86box/mem.h>
#include <86box/rom.h>
#include <86box/video.h>
#include <86box/vid_cga.h>
#include <86box/vid_colorplus.h>
#include <86box/vid_hercules.h>
#include <86box/vid_pvc4.h>

#define PVC4_MONO               0x80
#define PVC4_NINE_DOTS          0x20
#define PVC4_COLORPLUS_DISABLE  0x08
#define PVC4_MODE_VIDEO_ENABLE  0x04
#define PVC4_CRTC_PROTECT       0x02
#define PVC4_FORCE_80_COLUMNS   0x01
#define PVC4_CONFIG_IBM         0x40
#define PVC4_HERC_PAGE          0x02
#define PVC4_HERC_GRAPHICS      0x01

typedef struct {
    colorplus_t   color;
    hercules_t    herc;
    mem_mapping_t mapping;
    uint8_t       vram[0x10000];
    uint8_t       color_font[256][8];
    uint8_t       mono_font[256][16];
    uint8_t       mode;
    uint8_t       paradise;
    uint8_t       configuration;
    uint8_t       unlock_reads;
    uint32_t      last_mode_read;
    int           decoded;
} pvc4_t;

static video_timings_t pvc4_timings = {
    .type = VIDEO_ISA, .write_b = 8, .write_w = 16, .write_l = 32,
    .read_b = 8, .read_w = 16, .read_l = 32
};

static void
pvc4_update_mode(pvc4_t *dev)
{
    uint8_t mode = dev->mode;
    if (!(dev->paradise & PVC4_MODE_VIDEO_ENABLE))
        mode |= CGA_MODE_FLAG_VIDEO_ENABLE;
    if (dev->paradise & PVC4_FORCE_80_COLUMNS)
        mode |= CGA_MODE_FLAG_HIGHRES;

    dev->herc.ctrl = mode;
    dev->herc.text_dots = (dev->paradise & PVC4_NINE_DOTS) ? 9 : 8;
    cga_out(0x3d8, mode, &dev->color.cga);
    hercules_recalctimings(&dev->herc);

    if (!(mode & CGA_MODE_FLAG_GRAPHICS) || (dev->paradise & (PVC4_MONO | PVC4_COLORPLUS_DISABLE)))
        dev->color.control = 0;
}

static void
pvc4_update_aperture(pvc4_t *dev)
{
    const int mono = dev->paradise & PVC4_MONO;
    const uint32_t base = mono ? 0xb0000 : 0xb8000;
    const uint32_t size = mono && (dev->herc.ctrl2 & PVC4_HERC_PAGE) ? 0x10000 : 0x8000;
    if (dev->decoded)
        mem_mapping_set_addr(&dev->mapping, base, size);
}

static void
pvc4_select_renderer(pvc4_t *dev)
{
    const int mono = dev->paradise & PVC4_MONO;
    video_inform(mono ? VIDEO_FLAG_TYPE_MDA : VIDEO_FLAG_TYPE_CGA, &pvc4_timings);
    overscan_x = overscan_y = mono ? 0 : 16;
    timer_disable(mono ? &dev->color.cga.timer : &dev->herc.timer);
    timer_set_delay_u64(mono ? &dev->herc.timer : &dev->color.cga.timer, TIMER_USEC);
    video_force_resize_set(1);
}

static void
pvc4_set_paradise(pvc4_t *dev, uint8_t value)
{
    const uint8_t changed = dev->paradise ^ value;
    if (changed & PVC4_MONO) {
        pvc4_set_decode(dev, 0);
        dev->paradise = value;
        dev->herc.ctrl2 = 0;
        dev->mode &= 0x3d;
        pvc4_set_decode(dev, 1);
        pvc4_select_renderer(dev);
    } else {
        dev->paradise = value;
    }
    pvc4_update_mode(dev);
}

static uint8_t
pvc4_in(uint16_t port, void *priv)
{
    pvc4_t *dev = priv;
    cga_t *cga = &dev->color.cga;
    const uint8_t reg = port & 0xf;
    const int mono = dev->paradise & PVC4_MONO;
    const uint8_t ibm = (dev->configuration & PVC4_CONFIG_IBM) ? 0x10 : 0;

    switch (reg) {
        case 8:
            dev->unlock_reads = io_access_sequence - dev->last_mode_read == 1 && dev->unlock_reads ? 2 : 1;
            dev->last_mode_read = io_access_sequence;
            return dev->mode;
        case 9:
            if (mono)
                cga_out(0x3dc, 0, cga);
            return 0xff;
        case 0xa:
            if (mono)
                return 0x65 | ibm | (cga->lp_strobe ? 2 : 0) | ((dev->herc.status & 8) ? 0 : 0x80);
            return 0xe0 | ibm | cga_in(port, cga);
        case 0xb:
            cga_out(0x3db, 0, cga);
            return 0xff;
        case 0xc:
            if (!mono)
                cga_out(0x3dc, 0, cga);
            return 0xff;
        default:
            if (reg < 8 && (!(reg & 1) || (cga->crtcreg >= 0x0e && cga->crtcreg <= 0x11)))
                return cga_in(reg | 0x3d0, cga);
            return 0xff;
    }
}

static void
pvc4_out(uint16_t port, uint8_t value, void *priv)
{
    pvc4_t *dev = priv;
    cga_t *cga = &dev->color.cga;
    const uint8_t reg = port & 0xf;
    const int mono = dev->paradise & PVC4_MONO;
    const int unlocked = dev->unlock_reads == 2 && io_access_sequence - dev->last_mode_read == 1;
    dev->unlock_reads = 0;

    switch (reg) {
        case 8:
            dev->mode = value & (mono ? 0xbf : 0x3f);
            if (mono && !(dev->herc.ctrl2 & PVC4_HERC_GRAPHICS))
                dev->mode &= ~CGA_MODE_FLAG_GRAPHICS;
            if (mono && !(dev->herc.ctrl2 & PVC4_HERC_PAGE))
                dev->mode &= ~0x80;
            pvc4_update_mode(dev);
            break;
        case 9:
            if (mono)
                cga_out(0x3dc, 0, cga);
            else
                cga_out(port, value & 0x3f, cga);
            break;
        case 0xa:
            if (unlocked)
                dev->configuration = value;
            break;
        case 0xb:
            if (unlocked)
                pvc4_set_paradise(dev, value);
            else
                cga_out(0x3db, 0, cga);
            break;
        case 0xc:
            if (!mono)
                cga_out(port, value, cga);
            break;
        case 0xd:
            if (!mono && !(dev->paradise & PVC4_COLORPLUS_DISABLE) && (dev->mode & CGA_MODE_FLAG_GRAPHICS))
                dev->color.control = value & 0x70;
            break;
        case 0xf:
            if (mono) {
                dev->herc.ctrl2 = value & 3;
                if (!(value & PVC4_HERC_GRAPHICS))
                    dev->mode &= ~CGA_MODE_FLAG_GRAPHICS;
                if (!(value & PVC4_HERC_PAGE))
                    dev->mode &= ~0x80;
                pvc4_update_mode(dev);
                pvc4_update_aperture(dev);
            }
            break;
        default: {
            if (reg >= 8)
                break;
            if (!(reg & 1)) {
                cga_out(0x3d4, value, cga);
                break;
            }

            const int index = cga->crtcreg;
            if (index >= 0x10 || index == 8 || (dev->paradise & PVC4_CRTC_PROTECT))
                break;
            if (index == 3)
                value &= 0x0f;
            if (index == 0x0a)
                value &= 0x3f;
            cga_out(0x3d5, value, cga);
            dev->herc.crtc[index] = cga->crtc[index];
            hercules_recalctimings(&dev->herc);
            break;
        }
    }
}

static uint32_t
pvc4_mono_addr(const pvc4_t *dev, uint32_t addr)
{
    if ((dev->herc.ctrl2 & PVC4_HERC_GRAPHICS) || addr >= 0xb8000)
        return addr & 0xffff;
    return addr & 0x0fff;
}

static uint8_t
pvc4_read(uint32_t addr, void *priv)
{
    pvc4_t *dev = priv;
    if (dev->paradise & PVC4_MONO)
        return dev->vram[pvc4_mono_addr(dev, addr)];
    return colorplus_read(addr, &dev->color);
}

static void
pvc4_write(uint32_t addr, uint8_t value, void *priv)
{
    pvc4_t *dev = priv;
    if (dev->paradise & PVC4_MONO)
        dev->vram[pvc4_mono_addr(dev, addr)] = value;
    else
        colorplus_write(addr, value, &dev->color);
}

void
pvc4_set_decode(void *priv, int enabled)
{
    pvc4_t *dev = priv;
    if (dev->decoded == enabled)
        return;

    dev->decoded = enabled;
    if (dev->paradise & PVC4_MONO) {
        /* Leave 3BCh-3BEh to the motherboard or ISA printer port. */
        io_handler(enabled, 0x3b0, 0x0c, pvc4_in, NULL, NULL, pvc4_out, NULL, NULL, dev);
        io_handler(enabled, 0x3bf, 1, pvc4_in, NULL, NULL, pvc4_out, NULL, NULL, dev);
    } else {
        io_handler(enabled, 0x3d0, 0x10, pvc4_in, NULL, NULL, pvc4_out, NULL, NULL, dev);
    }

    if (enabled)
        pvc4_update_aperture(dev);
    else
        mem_mapping_disable(&dev->mapping);
}

static void
pvc4_speed_changed(void *priv)
{
    pvc4_t *dev = priv;
    cga_recalctimings(&dev->color.cga);
    hercules_recalctimings(&dev->herc);
}

static void
pvc4_load_font(pvc4_t *dev, uintptr_t switches)
{
    FILE *file = rom_fopen("roms/machines/pc10iii/cbm-pc10c-char-318086-02-e4c5.bin", "rb");
    if (!file)
        return;

    uint8_t rom[0x8000];
    const size_t size = fread(rom, 1, sizeof(rom), file);
    const int exact_size = size == sizeof(rom) && fgetc(file) == EOF;
    fclose(file);
    if (!exact_size)
        return;

    /* U607 A14 is SW1, A11 is inverted SW2, and A12 is CA7.
       A13 (CA13) selects the alternate font in the AT&T modes. */
    const unsigned bank = ((switches & PVC4_SWITCH_SCANDINAVIAN) ? 0 : 0x4000) |
                          ((switches & PVC4_SWITCH_MONO) ? 0 : 0x0800);
    for (unsigned chr = 0; chr < 256; chr++) {
        const unsigned offset = bank | ((chr & 0x7f) << 4) | ((chr & 0x80) << 5);
        for (unsigned row = 0; row < 16; row++) {
            /* The board connects ROM D0 to PVC4 CD7, through D7 to CD0. */
            uint8_t glyph = rom[offset + row];
            glyph = (glyph >> 4) | (glyph << 4);
            glyph = ((glyph & 0xcc) >> 2) | ((glyph & 0x33) << 2);
            glyph = ((glyph & 0xaa) >> 1) | ((glyph & 0x55) << 1);
            dev->mono_font[chr][row] = glyph;
            if (row < 8)
                dev->color_font[chr][row] = glyph;
        }
    }

    dev->color.cga.font = dev->color_font;
    dev->herc.font = dev->mono_font;
}

static void *
pvc4_init(const device_t *info)
{
    pvc4_t *dev = calloc(1, sizeof(*dev));
    cga_t *cga = &dev->color.cga;
    /* 312626 sheet 6: SW2 drives MA7 and MA5. RP604 and R640 strap MD. */
    dev->paradise = (info->local & PVC4_SWITCH_MONO) ? PVC4_MONO | PVC4_NINE_DOTS : 0;
    dev->configuration = 0xd7;
    dev->herc.dot_clock_hz = 16257000;
    cga->vram = dev->herc.vram = dev->vram;
    cga->monitor_used = dev->herc.monitor_index = monitor_index_global;
    cga->firstline = dev->herc.firstline = 1000;

    cga_palette = 0;
    cgapal_rebuild();
    cga_interpolate_init();
    hercules_init_palette(&dev->herc);
    pvc4_load_font(dev, info->local);
    timer_add(&dev->herc.timer, hercules_poll, &dev->herc, 0);
    timer_add(&cga->timer, colorplus_poll, &dev->color, 0);
    pvc4_update_mode(dev);
    pvc4_speed_changed(dev);
    pvc4_select_renderer(dev);

    mem_mapping_add(&dev->mapping, 0xb0000, 0x8000,
                    pvc4_read, NULL, NULL, pvc4_write, NULL, NULL, NULL, MEM_MAPPING_EXTERNAL, dev);
    pvc4_set_decode(dev, 1);
    return dev;
}

static void
pvc4_close(void *priv)
{
    free(priv);
}

const device_t pc10iii_pvc4_device = {
    .name = "Paradise PVC4",
    .internal_name = "pc10iii_pvc4",
    .init = pvc4_init,
    .close = pvc4_close,
    .speed_changed = pvc4_speed_changed
};
