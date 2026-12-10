/*
 * 86Box    Commodore PC 10/20-III motherboard I/O configuration register.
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
#include <86box/mouse.h>
#include <86box/plat_unused.h>
#include <86box/rtc_msm6242.h>
#include <86box/serial.h>
#include <86box/sio.h>
#include <86box/vid_pvc4.h>

#define PC10III_CONFIG_PORT 0x0230
#define PC10III_LPT_MASK    0x03
#define PC10III_COM_MASK    0x0c
#define PC10III_MOUSE       0x10
#define PC10III_RTC         0x40
#define PC10III_NOVID       0x80

typedef struct pc10iii_io_t {
    serial_t *uart;
    lpt_t    *lpt;
    void     *rtc;
    void     *mouse;
    void     *video;
    uint8_t   config;
    uint8_t   mono_sense;
} pc10iii_io_t;

static uint8_t
pc10iii_io_read(UNUSED(uint16_t port), void *priv)
{
    const pc10iii_io_t *dev = priv;
    return (dev->config & ~PC10III_NOVID) | dev->mono_sense;
}

static void
pc10iii_io_write(UNUSED(uint16_t port), uint8_t val, void *priv)
{
    pc10iii_io_t *dev = priv;
    /* Bit 7 is video control on write and the mono switch on read. */
    const uint8_t changed = dev->config ^ val;
    dev->config = val;

    if ((changed & PC10III_NOVID) && dev->video)
        pvc4_set_decode(dev->video, !(val & PC10III_NOVID));

    if (changed & PC10III_COM_MASK) {
        switch (val & PC10III_COM_MASK) {
            case 0x04:
                serial_setup(dev->uart, COM2_ADDR, COM2_IRQ);
                break;
            case 0x08:
                serial_setup(dev->uart, COM1_ADDR, COM1_IRQ);
                break;
            default:
                serial_setup(dev->uart, 0, 0xff);
                break;
        }
    }

    if (changed & PC10III_LPT_MASK) {
        static const uint16_t lpt_addr[] = { 0, LPT_MDA_ADDR, LPT1_ADDR, LPT2_ADDR };
        lpt_port_setup(dev->lpt, lpt_addr[val & PC10III_LPT_MASK]);
    }

    if (changed & PC10III_RTC)
        msm6242_set_decode(dev->rtc, !!(val & PC10III_RTC));
    if (changed & PC10III_MOUSE)
        mouse_pc10iii_set_decode(dev->mouse, !!(val & PC10III_MOUSE));
}

void
pc10iii_io_set_video(void *priv, void *video, int mono)
{
    pc10iii_io_t *dev = priv;
    dev->video = video;
    dev->mono_sense = mono ? 0x80 : 0;
}

static void
pc10iii_io_reset(void *priv)
{
    pc10iii_io_write(PC10III_CONFIG_PORT, 0, priv);
}

static void
pc10iii_io_close(void *priv)
{
    io_removehandler(PC10III_CONFIG_PORT, 1, pc10iii_io_read, NULL, NULL,
                     pc10iii_io_write, NULL, NULL, priv);
    free(priv);
}

static void *
pc10iii_io_init(UNUSED(const device_t *info))
{
    pc10iii_io_t *dev = calloc(1, sizeof(*dev));
    dev->uart  = device_add(&ns8250_onboard_device);
    lpt_ports[PARALLEL_MAX - 1].enabled = 1;
    dev->lpt   = device_add_inst(&lpt_port_device, PARALLEL_MAX);
    lpt_port_remove(dev->lpt);
    lpt_port_irq(dev->lpt, LPT1_IRQ);
    /* Keep all three ISA LPT addresses available to the global port initializer. */
    lpt_set_next_inst(0);
    dev->rtc   = device_add_params(&msm6242_commodore_device, (void *) (uintptr_t) 0x02c0);
    dev->mouse = device_add(&mouse_pc10iii_device);
    io_sethandler(PC10III_CONFIG_PORT, 1, pc10iii_io_read, NULL, NULL,
                  pc10iii_io_write, NULL, NULL, dev);
    return dev;
}

const device_t pc10iii_io_device = {
    .name          = "Commodore PC 10-III motherboard I/O",
    .internal_name = "pc10iii_io",
    .init          = pc10iii_io_init,
    .close         = pc10iii_io_close,
    .reset         = pc10iii_io_reset
};
