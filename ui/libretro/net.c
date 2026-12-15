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
 * Link interface v1 (RETRO_ENVIRONMENT_GET_LINK_INTERFACE). The port is on a
 * shared medium, a hub every console in the session is plugged into, and its
 * clock is the guest's QEMU_CLOCK_VIRTUAL in ns. It is attached only when the
 * machine runs deterministically, since only then does retro_run() cover a
 * fixed span of guest time and stop the vCPU at a grant:
 *
 * - retro_run() makes the frame-start advance before the guest runs, an
 *   advance at each grant it stops at, and the frame-end publish; every link
 *   call is made on its thread, with the vCPU parked.
 * - What the NIC sends while the guest runs is queued, and sent at the next
 *   advance, stamped at the promise then published, which it was sent before.
 * - What arrives is applied at its landing tick: a QEMU_CLOCK_VIRTUAL timer
 *   hands it to the NIC at that instant of guest time.
 * - The link is up while another console is on the hub, which is what a real
 *   port reports with a powered console at the other end of its cable; it
 *   changes only at a frame edge.
 *
 * The frames received and not yet handed over, the promise and the link
 * state go into the core's save state.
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
/* Ticks are QEMU_CLOCK_VIRTUAL nanoseconds */
#define LINK_CLOCK_RATE 1000000000ULL
/* How far ahead of where it stands the port promises: a frame's latency */
#define LINK_LOOKAHEAD_NS 2000000
#define MAX_FRAME RETRO_LINK_MAX_PAYLOAD
#define NIC_NAME "nvnet.0"
#define HUB_ID 0
#define STATE_VERSION 1

static const struct retro_link_port_info port_info = {
    .port = LINK_PORT,
    .protocol_id = RETRO_LINK_PROTOCOL_ETHERNET,
    .desc = "Ethernet",
    .clock_rate = LINK_CLOCK_RATE,
    .max_ports = 0,
    .flags = RETRO_LINK_PORT_SHARED_MEDIUM,
    .idle_ticks = 0,
};
static const struct retro_link_port_info *const port_list[] = {
    &port_info, NULL
};

typedef struct Frame {
    int64_t tick;
    size_t len;
    uint8_t data[];
} Frame;

/* The interface and the port: retro_run()'s thread */
static struct retro_link_interface iface;
static retro_link_port_t *handle;
static int64_t promise;
static int64_t grant = INT64_MAX;
static uint64_t frames_sent, frames_received, frames_dropped;

/* Sent by the NIC while the guest runs, for the next advance */
static GMutex tx_lock;
static GQueue tx_queue = G_QUEUE_INIT;

/* Received, by landing tick, until the NIC is handed them */
static GMutex rx_lock;
static GQueue rx_queue = G_QUEUE_INIT;
static QEMUTimer *rx_timer;

/* What the NIC has been told, with the BQL */
static NetClientState *link_nc;
static bool link_up;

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

static Frame *frame_new(int64_t tick, const void *data, size_t len)
{
    Frame *f = g_malloc(sizeof(Frame) + len);
    f->tick = tick;
    f->len = len;
    memcpy(f->data, data, len);
    return f;
}

static void clear_queue(GMutex *lock, GQueue *q)
{
    g_mutex_lock(lock);
    Frame *f;
    while ((f = g_queue_pop_head(q))) {
        g_free(f);
    }
    g_mutex_unlock(lock);
}

/* What the NIC sends, on the vCPU thread, at an instant of guest time */
static ssize_t link_receive(NetClientState *nc, const uint8_t *buf,
                            size_t size)
{
    /* With nobody to hear it, the frame is lost on the wire */
    if (handle && size <= MAX_FRAME) {
        g_mutex_lock(&tx_lock);
        g_queue_push_tail(&tx_queue, frame_new(0, buf, size));
        g_mutex_unlock(&tx_lock);
    }
    return size;
}

static NetClientInfo link_info = {
    .type = NET_CLIENT_DRIVER_NONE,
    .size = sizeof(NetClientState),
    .receive = link_receive,
};

/* With the BQL */
static void set_link(bool up, bool quiet)
{
    if (!link_nc) {
        return;
    }

    Error *err = NULL;
    qmp_set_link(NIC_NAME, up, &err);
    if (err) {
        queue_log(RETRO_LOG_WARN, "[Ethernet] could not set the link %s: %s",
                  up ? "up" : "down", error_get_pretty(err));
        error_free(err);
        return;
    }
    if (link_up != up && !quiet) {
        queue_log(RETRO_LOG_INFO, "[Ethernet] link %s", up ? "up" : "down");
    }
    link_up = up;
}

static void arm_rx_timer(void)
{
    g_mutex_lock(&rx_lock);
    Frame *head = g_queue_peek_head(&rx_queue);
    if (head) {
        timer_mod(rx_timer, head->tick);
    } else {
        timer_del(rx_timer);
    }
    g_mutex_unlock(&rx_lock);
}

/* At a frame's landing tick, with the BQL: hand it to the NIC */
static void rx_deliver(void *opaque)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (;;) {
        g_mutex_lock(&rx_lock);
        Frame *f = g_queue_peek_head(&rx_queue);
        if (!f || f->tick > now) {
            g_mutex_unlock(&rx_lock);
            break;
        }
        g_queue_pop_head(&rx_queue);
        g_mutex_unlock(&rx_lock);

        /*
         * A NIC that cannot take a frame now loses it, as a real one does: a
         * frame queued for later would be state no save holds
         */
        if (link_up && qemu_can_send_packet(link_nc)) {
            qemu_send_packet(link_nc, f->data, f->len);
            frames_received++;
        } else {
            frames_dropped++;
        }
        g_free(f);
    }
    arm_rx_timer();
}

static gint by_tick(gconstpointer a, gconstpointer b, gpointer user)
{
    const Frame *x = a, *y = b;
    return x->tick < y->tick ? -1 : x->tick > y->tick;
}

/* After every advance: take what has become receivable, for its landing */
static void drain_rx(void)
{
    static uint8_t buf[MAX_FRAME];
    bool any = false;

    for (;;) {
        uint64_t tick;
        unsigned from;
        size_t len = sizeof(buf);
        if (!iface.recv_msg(handle, &tick, &from, buf, &len)) {
            if (!len) {
                break;
            }
            /* Longer than any frame: not for this port */
            iface.recv_msg(handle, NULL, NULL, NULL, NULL);
            continue;
        }
        g_mutex_lock(&rx_lock);
        /* Equal ticks keep the bus's order */
        g_queue_insert_sorted(&rx_queue, frame_new(tick, buf, len), by_tick,
                              NULL);
        g_mutex_unlock(&rx_lock);
        any = true;
    }
    if (any) {
        arm_rx_timer();
    }
}

/* Before every advance: what the NIC sent, stamped at the promise */
static void flush_tx(void)
{
    for (;;) {
        g_mutex_lock(&tx_lock);
        Frame *f = g_queue_pop_head(&tx_queue);
        g_mutex_unlock(&tx_lock);
        if (!f) {
            break;
        }
        if (iface.send_msg(handle, promise, RETRO_LINK_BROADCAST, f->data,
                           f->len)) {
            frames_sent++;
        }
        g_free(f);
    }
}

static void advance(int64_t now, int64_t end, uint32_t *wake)
{
    flush_tx();
    promise = MAX(promise, now + LINK_LOOKAHEAD_NS);
    uint64_t g = iface.advance(handle, now, promise, MIN(promise, end), wake);
    grant = g == RETRO_LINK_UNBOUNDED ? INT64_MAX : (int64_t)g;
    drain_rx();
}

void xemu_libretro_net_frame_start(int64_t now, int64_t end)
{
    grant = INT64_MAX;
    if (!handle) {
        return;
    }

    uint32_t wake = 0;
    advance(now, end, &wake);

    /* Membership changes only at a frame edge, which this is */
    unsigned count = 0;
    if (iface.peers(handle, &count) < 0) {
        count = 0;
    }
    bool up = count >= 2;
    if (up != link_up) {
        xemu_main_loop_lock();
        set_link(up, false);
        xemu_main_loop_unlock();
    }
}

int64_t xemu_libretro_net_grant(void)
{
    return handle ? grant : INT64_MAX;
}

void xemu_libretro_net_advance(int64_t now, int64_t end)
{
    if (handle) {
        advance(now, end, NULL);
    }
}

void xemu_libretro_net_frame_end(int64_t end)
{
    if (!handle) {
        return;
    }
    flush_tx();
    promise = MAX(promise, end);
    iface.advance(handle, end, promise, end, NULL);
    grant = INT64_MAX;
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
        link_nc = NULL;
        return;
    }
    rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rx_deliver, NULL);

    /* Cabled to nothing until the bus says otherwise */
    set_link(false, true);
}

void xemu_libretro_net_attach(bool (*environ_cb)(unsigned cmd, void *data),
                              bool deterministic)
{
    struct retro_link_interface found;
    memset(&found, 0, sizeof(found));
    found.interface_version = RETRO_LINK_INTERFACE_VERSION;
    found.ports = port_list;

    handle = NULL;
    frames_sent = frames_received = frames_dropped = 0;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &found)) {
        xemu_libretro_log(RETRO_LOG_INFO, "[Ethernet] the frontend has no "
                          "link bus; the network port stays unplugged\n");
        return;
    }
    iface = found;
    if (!deterministic) {
        xemu_libretro_log(RETRO_LOG_WARN, "[Ethernet] link play needs "
                          "System > Deterministic Timing on (it takes a "
                          "restart); the network port stays unplugged\n");
        return;
    }

    handle = iface.attach(LINK_PORT, RETRO_LINK_PROTOCOL_ETHERNET,
                          LINK_CLOCK_RATE);
    if (!handle) {
        xemu_libretro_log(RETRO_LOG_WARN, "[Ethernet] could not attach link "
                          "port %d\n", LINK_PORT);
        return;
    }
    xemu_libretro_log(RETRO_LOG_INFO, "[Ethernet] attached to link port %d "
                      "(%s)\n", LINK_PORT, RETRO_LINK_PROTOCOL_ETHERNET);
}

void xemu_libretro_net_detach(void)
{
    retro_link_port_t *h = handle;
    handle = NULL;
    if (!h) {
        return;
    }

    iface.detach(h);
    clear_queue(&tx_lock, &tx_queue);
    clear_queue(&rx_lock, &rx_queue);
    xemu_libretro_log(RETRO_LOG_INFO, "[Ethernet] detached: %" PRIu64
                      " frames sent, %" PRIu64 " received, %" PRIu64
                      " dropped\n", frames_sent, frames_received,
                      frames_dropped);
}

/*
 * The state, at a frame edge: the version, whether the link is up, the
 * promise, then each frame not yet handed to the NIC: landing tick, length
 * and bytes. All little endian.
 */
static void put_le(GByteArray *out, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        uint8_t b = v >> (8 * i);
        g_byte_array_append(out, &b, 1);
    }
}

static bool get_le(const uint8_t **p, const uint8_t *end, uint64_t *v,
                   int bytes)
{
    if (end - *p < bytes) {
        return false;
    }
    *v = 0;
    for (int i = 0; i < bytes; i++) {
        *v |= (uint64_t)(*p)[i] << (8 * i);
    }
    *p += bytes;
    return true;
}

GByteArray *xemu_libretro_net_save_state(void)
{
    GByteArray *out = g_byte_array_new();
    put_le(out, STATE_VERSION, 4);
    put_le(out, link_up, 1);
    put_le(out, promise, 8);

    g_mutex_lock(&rx_lock);
    put_le(out, g_queue_get_length(&rx_queue), 4);
    for (GList *l = rx_queue.head; l; l = l->next) {
        Frame *f = l->data;
        put_le(out, f->tick, 8);
        put_le(out, f->len, 4);
        g_byte_array_append(out, f->data, f->len);
    }
    g_mutex_unlock(&rx_lock);
    return out;
}

bool xemu_libretro_net_load_state(const void *data, size_t size)
{
    const uint8_t *p = data, *end = p + size;
    uint64_t version, up, prom, count;
    if (!get_le(&p, end, &version, 4) || version != STATE_VERSION ||
        !get_le(&p, end, &up, 1) || !get_le(&p, end, &prom, 8) ||
        !get_le(&p, end, &count, 4)) {
        return false;
    }

    GQueue frames = G_QUEUE_INIT;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t tick, len;
        if (!get_le(&p, end, &tick, 8) || !get_le(&p, end, &len, 4) ||
            len > MAX_FRAME || end - p < len) {
            Frame *f;
            while ((f = g_queue_pop_head(&frames))) {
                g_free(f);
            }
            return false;
        }
        g_queue_push_tail(&frames, frame_new(tick, p, len));
        p += len;
    }

    clear_queue(&tx_lock, &tx_queue);
    clear_queue(&rx_lock, &rx_queue);
    g_mutex_lock(&rx_lock);
    rx_queue = frames;
    g_mutex_unlock(&rx_lock);
    promise = prom;
    grant = INT64_MAX;

    /*
     * With the BQL, as the caller holds it. The NIC's registers came with the
     * state: only the host's side of the link is set, which tells the NIC
     * nothing that would change them.
     */
    NetClientState *ncs[MAX_QUEUE_NUM];
    int queues = qemu_find_net_clients_except(NIC_NAME, ncs,
                                              NET_CLIENT_DRIVER__MAX,
                                              MAX_QUEUE_NUM);
    for (int i = 0; i < queues; i++) {
        ncs[i]->link_down = !up;
    }
    link_up = up;
    if (rx_timer) {
        arm_rx_timer();
    }
    return true;
}
