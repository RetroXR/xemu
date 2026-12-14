/*
 * xemu libretro frontend - the Ethernet port on the frontend's link bus
 *
 * The console's network port is a client on the NIC's hub, like the netdev
 * that standalone xemu adds for NAT, UDP or pcap. What the NIC sends goes to
 * every other console on the frontend's link bus (protocol "ethernet": one
 * message is one Ethernet II frame from the destination MAC on, without
 * preamble or FCS, delivered to every peer as a hub repeats it), and what
 * arrives from them is handed to the NIC, which filters on its own address
 * as a real one does. Several cores speak the same wire, so an Xbox can
 * share a hub with consoles of other kinds and ignore their traffic.
 *
 * The machine free-runs in real time and cannot be held at a tick, so it
 * never waits on the bus: it publishes where its virtual clock is, with a
 * horizon far ahead so that a peer which does keep to ticks is never held
 * back by it, and asks to advance no further than it already is, which is
 * granted at once. Frames are handed over as soon as they arrive. The link
 * is up while another console is attached to the same bus, which is what a
 * real port reports with a powered console at the other end of its cable.
 *
 * Copyright (c) 2026 xemu contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-net.h"
#include "net/net.h"
#include "net/hub.h"
#include "xemu-libretro.h"
#include "libretro.h"

/* The Xbox has no other link port, so its Ethernet port is the first */
#define LINK_PORT 0
#define LINK_PROTOCOL "ethernet"
/* Ticks are QEMU_CLOCK_VIRTUAL nanoseconds */
#define LINK_CLOCK_RATE 1000000000ULL
#define LINK_HORIZON_NS (60 * NANOSECONDS_PER_SECOND)
#define POLL_INTERVAL_NS (1 * SCALE_MS)
#define MAX_FRAME 4096
#define MAX_FRAMES_PER_POLL 256
#define NIC_NAME "nvnet.0"
#define HUB_ID 0

/* The interface and the attached port: set by the frontend's thread */
static GMutex link_lock;
static struct retro_link_interface iface;
static bool have_iface;
static retro_link_port_t *handle;
static uint64_t frames_sent, frames_received, frames_dropped;

/* Main loop only */
static NetClientState *link_nc;
static QEMUTimer *poll_timer;
static int link_up = -1;
static uint8_t (*rx_frames)[MAX_FRAME];
static size_t rx_lengths[MAX_FRAMES_PER_POLL];

static void queue_log(int level, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void queue_log(int level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    xemu_libretro_queue_log(level, msg);
    g_free(msg);
}

/* What the NIC sends, on whichever thread it sends it */
static ssize_t link_receive(NetClientState *nc, const uint8_t *buf,
                            size_t size)
{
    if (size > MAX_FRAME) {
        return size;
    }

    g_mutex_lock(&link_lock);
    if (handle) {
        uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (iface.send_msg(handle, now, RETRO_LINK_BROADCAST, buf, size)) {
            frames_sent++;
        }
    }
    g_mutex_unlock(&link_lock);

    /* With nobody to hear it, the frame is lost on the wire */
    return size;
}

static NetClientInfo link_info = {
    .type = NET_CLIENT_DRIVER_NONE,
    .size = sizeof(NetClientState),
    .receive = link_receive,
};

static void set_link(bool up)
{
    if (link_up == up) {
        return;
    }
    link_up = up;

    Error *err = NULL;
    qmp_set_link(NIC_NAME, up, &err);
    if (err) {
        queue_log(RETRO_LOG_WARN, "[Ethernet] could not set the link %s: %s",
                  up ? "up" : "down", error_get_pretty(err));
        error_free(err);
        return;
    }
    queue_log(RETRO_LOG_WARN, "[Ethernet] link %s", up ? "up" : "down");
}

static void link_poll(void *opaque)
{
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned count = 0;
    int n = 0;

    g_mutex_lock(&link_lock);
    if (handle) {
        /* Publish, never wait: a request no further than here is granted */
        iface.advance(handle, now, now + LINK_HORIZON_NS, 0, NULL);

        /*
         * Copied out first: the hub may answer a frame on the spot, through
         * link_receive, which takes the lock again.
         */
        while (n < MAX_FRAMES_PER_POLL) {
            uint64_t tick;
            unsigned from;
            size_t len = MAX_FRAME;
            if (!iface.recv_msg(handle, &tick, &from, rx_frames[n], &len)) {
                break;
            }
            rx_lengths[n++] = len;
        }
        if (iface.peers(handle, &count) < 0) {
            count = 0;
        }
    }
    g_mutex_unlock(&link_lock);

    set_link(count >= 2);

    for (int i = 0; i < n; i++) {
        if (link_up) {
            /* Queued by QEMU while the NIC has no room, up to a limit */
            qemu_send_packet(link_nc, rx_frames[i], rx_lengths[i]);
            qatomic_inc(&frames_received);
        } else {
            qatomic_inc(&frames_dropped);
        }
    }

    timer_mod(poll_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + POLL_INTERVAL_NS);
}

void xemu_libretro_net_init(void)
{
    assert(bql_locked());

    if (link_nc) {
        return;
    }

    link_nc = qemu_new_net_client(&link_info, NULL, "xemu-link", "xemu-link");
    if (!net_hub_add_port(HUB_ID, "xemu-link-hubport", link_nc)) {
        xemu_libretro_log(RETRO_LOG_WARN,
                          "[Ethernet] could not join the NIC's hub\n");
        return;
    }
    rx_frames = g_malloc(MAX_FRAMES_PER_POLL * MAX_FRAME);

    /* Cabled to nothing until the bus says otherwise */
    set_link(false);

    poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, link_poll, NULL);
    timer_mod(poll_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + POLL_INTERVAL_NS);
}

void xemu_libretro_net_attach(bool (*environ_cb)(unsigned cmd, void *data))
{
    struct retro_link_interface found = { 0 };
    found.interface_version = RETRO_LINK_INTERFACE_VERSION;
    bool ok = environ_cb(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &found);

    g_mutex_lock(&link_lock);
    if (handle) {
        iface.detach(handle);
        handle = NULL;
    }
    have_iface = ok;
    if (ok) {
        iface = found;
        handle = iface.attach(LINK_PORT, LINK_PROTOCOL, LINK_CLOCK_RATE);
    }
    frames_sent = frames_received = frames_dropped = 0;
    bool attached = handle != NULL;
    g_mutex_unlock(&link_lock);

    if (!ok) {
        xemu_libretro_log(RETRO_LOG_INFO, "[Ethernet] the frontend has no "
                          "link bus; the network port stays unplugged\n");
    } else if (!attached) {
        xemu_libretro_log(RETRO_LOG_WARN, "[Ethernet] could not attach link "
                          "port %d\n", LINK_PORT);
    } else {
        xemu_libretro_log(RETRO_LOG_WARN, "[Ethernet] attached to link port "
                          "%d (%s)\n", LINK_PORT, LINK_PROTOCOL);
    }
}

void xemu_libretro_net_detach(void)
{
    g_mutex_lock(&link_lock);
    retro_link_port_t *h = handle;
    handle = NULL;
    if (h) {
        iface.detach(h);
    }
    uint64_t sent = frames_sent;
    g_mutex_unlock(&link_lock);

    if (h) {
        xemu_libretro_log(RETRO_LOG_WARN, "[Ethernet] detached: %" PRIu64
                          " frames sent, %" PRIu64 " received, %" PRIu64
                          " dropped\n", sent, qatomic_read(&frames_received),
                          qatomic_read(&frames_dropped));
    }
}
