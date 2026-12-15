/*
 * xemu libretro frontend
 *
 * Takes the place of ui/xemu.c when xemu is built as a libretro core.
 *
 * QEMU is neither frame-stepped nor re-entrant, so the machine free-runs on
 * its own threads exactly as it does in standalone xemu. retro_run() only
 * picks up the most recent frame, drains the audio queue and forwards input.
 * For the same reason the machine is created once per process: unloading a
 * game pauses it, and loading the next one swaps the disc and resets.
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
#include "qemu/module.h"
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "exec/icount.h"
#include "system/cpus.h"
#include "migration/snapshot.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-block.h"
#include "block/accounting.h"
#include "block/block-global-state.h"
#include "ui/console.h"
#include "system/block-backend.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "tcg/startup.h"
#include "hw/xbox/smbus.h"
#include "hw/xbox/eeprom_generation.h"
#include "hw/xbox/nv2a/nv2a.h"
#include "hw/xbox/nv2a/debug.h"
#include "ui/xemu-input.h"
#include "ui/xemu-settings.h"
#include "xemu-version.h"
#include "xemu-libretro.h"
#include "libretro.h"

#include <locale.h>
#include <glib/gstdio.h>

#ifndef _WIN32
#include <dlfcn.h>
#endif

#define BASE_WIDTH 640
#define BASE_HEIGHT 480
#define VBLANK_INTERVAL_NS 16666666LL
/*
 * How long retro_run() waits for the core thread's frame. A frame takes a few
 * ms (15 at most, measured with Halo); a longer wait only happens while the
 * GPU emulation is busy (a level loading, a shader compiling), and blocking
 * then holds the frontend's frame, its audio and the vblanks it drives. So it
 * gives up after a little more than a frame and shows the last picture again.
 */
#define FRAME_TIMEOUT_US 20000
#define START_TIMEOUT_US (60 * G_USEC_PER_SEC)
#define AUDIO_FRAMES_PER_RUN 2048
#define FRAME_RATE 60.0
/*
 * Deterministic mode: each retro_run() covers this much guest time
 * (QEMU_CLOCK_VIRTUAL ns, which icount counts in instructions), and the guest
 * runs only inside retro_run(). 1/60 s, rounded to a whole ns.
 */
#define FRAME_SPAN_NS 16666667LL
#define DET_FRAME_RATE (1e9 / FRAME_SPAN_NS)
#define DEVICE_CONTROLLER_S RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0)

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_t audio_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;
static struct retro_rumble_interface rumble_iface;
static bool have_rumble;
static bool can_dupe;
static GThread *retro_thread;

/*
 * The machine runs deterministically: icount with a fixed shift and no
 * sleeping, so that the guest's clock counts instructions; the vCPU runs only
 * up to a limit retro_run() sets (icount_run_until()); and every device that
 * did something at a moment of the host's choosing does it at an instant of
 * guest time instead. Chosen when the machine is created.
 */
static bool det_mode;
/* The guest time (QEMU_CLOCK_VIRTUAL ns) of the current frame edge */
static int64_t frame_edge;
static QEMUTimer *vblank_timer;
static void drop_state_cache(void);
/* The frontend has no picture of this machine's to repeat after a load */
static bool no_dupe;

typedef enum FrameState {
    FRAME_IDLE,
    FRAME_REQUESTED,
    FRAME_READY,
} FrameState;

/* Everything below is shared with the core thread, under state_lock */
static GMutex state_lock;
static GCond state_cond;
static enum { CORE_STOPPED, CORE_STARTING, CORE_RUNNING, CORE_FAILED } core_state;
static FrameState frame_state;
static bool frame_valid;
static XemuLibretroFrame frame;
static bool cmd_reset, cmd_pause, cmd_resume, cmd_eject, cmd_sync_ports;
static unsigned cmds_posted, cmds_done;
static char *cmd_load_disc;
static int cmd_scale;

static QemuThread core_thread, qemu_thread, vblank_thread;
static QemuSemaphore display_init_sem;
static bool qemu_exiting;
static DisplayChangeListener dcl;

static unsigned geom_width = BASE_WIDTH, geom_height = BASE_HEIGHT;
static bool geom_widescreen;
static bool geom_dirty;
static enum { ASPECT_AUTO, ASPECT_4_3, ASPECT_16_9 } aspect_mode;
static int surface_scale = 1;
static bool game_loaded;

/*
 * The console this module's machine is, from 1, or 0 before it is created.
 * Console 1 keeps its disks in <save>/xemu, the others in a folder of it.
 */
#define MAX_CONSOLES 8
static int machine_console;

static char *machine_save_dir(const char *save_dir)
{
    if (machine_console > 1) {
        char *name = g_strdup_printf("console%d", machine_console);
        char *dir = g_build_filename(save_dir, "xemu", name, NULL);
        g_free(name);
        return dir;
    }
    return g_build_filename(save_dir, "xemu", NULL);
}

/* ------------------------------------------------------------------------ */

void xemu_libretro_log(int level, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    /* Frontends do not promise that their callbacks are thread safe */
    if (log_cb && g_thread_self() == retro_thread) {
        log_cb((enum retro_log_level)level, "[xemu] %s", buf);
    } else {
        fprintf(stderr, "[xemu] %s", buf);
    }
}

void xemu_main_loop_lock(void)
{
    qemu_mutex_lock_main_loop();
    bql_lock();
}

void xemu_main_loop_unlock(void)
{
    bql_unlock();
    qemu_mutex_unlock_main_loop();
}

static void eject_disc(Error **errp)
{
    Error *error = NULL;

    xbox_smc_eject_button();
    xemu_settings_set_string(&g_config.sys.files.dvd_path, "");

    qmp_eject("ide0-cd1", NULL, true, false, &error);
    if (error) {
        error_propagate(errp, error);
    }

    xbox_smc_update_tray_state();
}

static void load_disc(const char *path, Error **errp)
{
    Error *error = NULL;

    xbox_smc_eject_button();
    xemu_settings_set_string(&g_config.sys.files.dvd_path, "");

    qmp_blockdev_change_medium("ide0-cd1", NULL, path, "raw", false, false,
                               false, 0, &error);
    if (error) {
        error_propagate(errp, error);
    } else {
        xemu_settings_set_string(&g_config.sys.files.dvd_path, path);
    }

    xbox_smc_update_tray_state();
}

/* ------------------------------------------------------------------------ */
/* QEMU display                                                             */

static void xlr_gfx_switch(DisplayChangeListener *l, DisplaySurface *surface)
{
    xemu_libretro_video_set_surface(surface);
}

static bool xlr_gfx_check_format(DisplayChangeListener *l,
                                 pixman_format_code_t format)
{
    switch (format) {
    case PIXMAN_BE_b8g8r8x8:
    case PIXMAN_BE_b8g8r8a8:
    case PIXMAN_r5g6b5:
        return true;
    default:
        return false;
    }
}

static const DisplayChangeListenerOps dcl_ops = {
    .dpy_name = "xemu-libretro",
    .dpy_gfx_switch = xlr_gfx_switch,
    .dpy_gfx_check_format = xlr_gfx_check_format,
};

/* Sleep for most of the wait, then spin: sleeping alone is too coarse */
static void delay_until(int64_t deadline_ns)
{
#ifdef _WIN32
    const int64_t spin_ns = 1500000;
#else
    /* Timers are fine grained here, and the core that spins is missed */
    const int64_t spin_ns = 200000;
#endif

    int64_t remaining = deadline_ns - qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (remaining > spin_ns) {
        g_usleep((remaining - spin_ns) / 1000);
    }
    while (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) < deadline_ns) {
        /* spin */
    }
}

/*
 * One vblank for every retro_run(), posted as it returns, so that the game
 * presents in step with the frontend. A vblank of its own clock beats against
 * the frontend's: a 30 fps game's flip then lands now just before and now just
 * after the frontend picks a frame up, and every so often a frame is shown for
 * three frontend frames and the next for one, a judder twice a second. Posted
 * at the end of retro_run(), the flip has a whole frame to land before the
 * next one collects it. While the frontend is not calling, the clock below
 * keeps the guest's vblanks coming.
 */
static GMutex vblank_lock;
static GCond vblank_cond;
static unsigned vblank_requests;
/* Vblanks the core's clock gave while the frontend was not calling */
static unsigned clock_vblanks;

static void post_vblank(void)
{
    g_mutex_lock(&vblank_lock);
    vblank_requests++;
    g_cond_signal(&vblank_cond);
    g_mutex_unlock(&vblank_lock);
}

/* True when the frontend asked for this vblank, false when the clock did */
static bool wait_vblank(int64_t *next_vblank)
{
    g_mutex_lock(&vblank_lock);
    /* Two intervals without a frame: the frontend has stopped calling */
    int64_t deadline =
        g_get_monotonic_time() + 2 * VBLANK_INTERVAL_NS / SCALE_US;
    while (!vblank_requests && !qatomic_read(&qemu_exiting)) {
        if (!g_cond_wait_until(&vblank_cond, &vblank_lock, deadline)) {
            break;
        }
    }
    bool driven = vblank_requests > 0;
    if (driven) {
        vblank_requests--;
    }
    g_mutex_unlock(&vblank_lock);

    if (driven) {
        *next_vblank = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        return true;
    }

    *next_vblank += VBLANK_INTERVAL_NS;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (now < *next_vblank) {
        delay_until(*next_vblank);
    } else if (now > *next_vblank + VBLANK_INTERVAL_NS) {
        *next_vblank = now;
    }
    return false;
}

static void *vblank_thread_fn(void *opaque)
{
    int64_t next_vblank = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    bool said = false;

    while (!qatomic_read(&qemu_exiting)) {
        if (wait_vblank(&next_vblank)) {
            if (!said) {
                said = true;
                xemu_libretro_queue_log(RETRO_LOG_WARN,
                                        "[Pace] vblanks follow the frontend");
            }
        } else {
            /* Counted, not logged: every pause of the frontend is one */
            qatomic_inc(&clock_vblanks);
        }

        if (!qatomic_read(&qemu_exiting)) {
            xemu_main_loop_lock();
            graphic_hw_update(dcl.con);
            xemu_main_loop_unlock();
        }
    }

    return NULL;
}

/* Deterministic mode: a vblank at every frame edge, in guest time */
static void det_vblank(void *opaque)
{
    graphic_hw_update(dcl.con);
    /* The vblank of the next frame edge: edges are whole spans from 0 */
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(vblank_timer, (now / FRAME_SPAN_NS + 1) * FRAME_SPAN_NS);
}

static void display_early_init(DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_XEMU);
    display_opengl = 1;
}

static void display_init(DisplayState *ds, DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_XEMU);

    QemuConsole *con = qemu_console_lookup_by_index(0);
    assert(con != NULL);
    dcl.ops = &dcl_ops;
    dcl.con = con;
    register_displaychangelistener(&dcl);

    if (det_mode) {
        vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, det_vblank, NULL);
        timer_mod(vblank_timer, FRAME_SPAN_NS);
    } else {
        qemu_thread_create(&vblank_thread, "vblank-timer", vblank_thread_fn,
                           NULL, QEMU_THREAD_JOINABLE);
    }

    qemu_sem_post(&display_init_sem);
}

static QemuDisplay qemu_display_xemu = {
    .type = DISPLAY_TYPE_XEMU,
    .early_init = display_early_init,
    .init = display_init,
};

static void register_xemu_display(void)
{
    qemu_display_register(&qemu_display_xemu);
}

type_init(register_xemu_display);

/* ------------------------------------------------------------------------ */
/* Core thread                                                              */

static void *qemu_thread_fn(void *opaque)
{
    static char arg0[] = "xemu";
    static char arg_trace[] = "-trace";
    static char *argv[1 + 2 * 8 + 6 + 1] = { arg0 };
    int argc = 1;

    if (det_mode) {
        /*
         * The guest's clock counts instructions, 2 ns each, and idle time
         * passes at once; its calendar starts at a fixed date and runs on
         * that clock; and nothing plays sound on the host's schedule.
         */
        static char a_icount[] = "-icount", v_icount[] = "shift=1,sleep=off";
        static char a_rtc[] = "-rtc";
        static char v_rtc[] = "base=2001-11-15T12:00:00,clock=vm";
        static char a_audio[] = "-audio", v_audio[] = "none";
        argv[argc++] = a_icount;
        argv[argc++] = v_icount;
        argv[argc++] = a_rtc;
        argv[argc++] = v_rtc;
        argv[argc++] = a_audio;
        argv[argc++] = v_audio;
        xemu_deterministic = true;
        /* Parked at the start until the first retro_run() */
        icount_set_run_limit(0);
    }

    /* QEMU trace events, e.g. "usb_msd_*,usb_desc_*", go to stderr */
    const char *trace = g_getenv("XEMU_LIBRETRO_TRACE");
    char **patterns = g_strsplit(trace ?: "", ",", 8);
    for (int i = 0; patterns[i]; i++) {
        if (*patterns[i]) {
            argv[argc++] = arg_trace;
            argv[argc++] = patterns[i];
        }
    }

    /* Lets a profiler of the frontend tell the machine's threads apart */
    qemu_thread_naming(true);
    qemu_init(argc, argv);
    qemu_main_loop();
    qatomic_set(&qemu_exiting, true);
    bql_unlock();
    qemu_mutex_unlock_main_loop();
    return NULL;
}

static void set_core_state(int state)
{
    g_mutex_lock(&state_lock);
    core_state = state;
    g_cond_broadcast(&state_cond);
    g_mutex_unlock(&state_lock);
}

static void process_commands(void)
{
    g_mutex_lock(&state_lock);
    bool reset = cmd_reset, pause = cmd_pause, resume = cmd_resume;
    bool eject = cmd_eject, sync_ports = cmd_sync_ports;
    char *disc_path = cmd_load_disc;
    int scale = cmd_scale;
    cmd_reset = cmd_pause = cmd_resume = cmd_eject = cmd_sync_ports = false;
    cmd_load_disc = NULL;
    cmd_scale = 0;
    unsigned posted = cmds_posted;
    g_mutex_unlock(&state_lock);

    if (!reset && !pause && !resume && !eject && !sync_ports && !disc_path &&
        !scale) {
        return;
    }

    xemu_main_loop_lock();

    if (scale) {
        nv2a_set_surface_scale_factor(scale);
    }
    if (sync_ports) {
        xemu_libretro_input_sync_ports();
    }
    if (pause && runstate_is_running()) {
        vm_stop(RUN_STATE_PAUSED);
    }
    if (eject) {
        Error *err = NULL;
        eject_disc(&err);
        if (err) {
            error_report_err(err);
        }
    }
    if (disc_path) {
        Error *err = NULL;
        load_disc(disc_path, &err);
        if (err) {
            error_report_err(err);
        }
        g_free(disc_path);
    }
    if (reset && det_mode) {
        /* At the frame edge, where the vCPU is parked */
        pause_all_vcpus();
        qemu_system_reset(SHUTDOWN_CAUSE_HOST_UI);
        resume_all_vcpus();
    } else if (reset) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_HOST_UI);
    }
    if (resume && !runstate_is_running()) {
        vm_start();
    }

    xemu_main_loop_unlock();

    g_mutex_lock(&state_lock);
    cmds_done = posted;
    g_cond_broadcast(&state_cond);
    g_mutex_unlock(&state_lock);
}

/*
 * Frontends on mobile devices get killed without unloading the core, and the
 * images only reach the disk when the guest or a pause flushes them. Flush
 * once the guest has stopped writing, which is when a save is complete.
 */
static void flush_written_disks(void)
{
    static int64_t next_check;
    static uint64_t seen_bytes, flushed_bytes;

    int64_t now = g_get_monotonic_time();
    if (now < next_check) {
        return;
    }
    next_check = now + G_USEC_PER_SEC;

    xemu_main_loop_lock();
    uint64_t written = 0;
    for (BlockBackend *blk = blk_all_next(NULL); blk;
         blk = blk_all_next(blk)) {
        written += blk_get_stats(blk)->nr_bytes[BLOCK_ACCT_WRITE];
    }
    if (written != flushed_bytes && written == seen_bytes) {
        bdrv_flush_all();
        flushed_bytes = written;
    }
    seen_bytes = written;
    xemu_main_loop_unlock();
}

static void report_memory_units(void)
{
    static int64_t next_check;

    int64_t now = g_get_monotonic_time();
    if (now < next_check) {
        return;
    }
    next_check = now + G_USEC_PER_SEC / 2;

    xemu_main_loop_lock();
    xemu_libretro_input_report_memory_units();
    xemu_main_loop_unlock();
}

static void *core_thread_fn(void *opaque)
{
    if (!xemu_libretro_video_init()) {
        set_core_state(CORE_FAILED);
        return NULL;
    }
    /* The renderer takes its contexts from here to its own thread */
    xemu_libretro_video_release_current();

    qemu_sem_init(&display_init_sem, 0);
    qemu_thread_create(&qemu_thread, "qemu_main", qemu_thread_fn, NULL,
                       QEMU_THREAD_JOINABLE);
    qemu_sem_wait(&display_init_sem);

    /* See main() in ui/xemu.c */
    tcg_register_init_ctx();
    qemu_set_current_aio_context(qemu_get_aio_context());

    xemu_main_loop_lock();
    xemu_input_init();
    xemu_libretro_net_init();
    xemu_main_loop_unlock();

    if (!xemu_libretro_video_make_current()) {
        set_core_state(CORE_FAILED);
        return NULL;
    }

    set_core_state(CORE_RUNNING);

    while (!qatomic_read(&qemu_exiting)) {
        xemu_libretro_video_pump_events();

        if (!det_mode) {
            /* Deterministic: retro_run() makes them at a frame edge */
            process_commands();
        }
        flush_written_disks();
        report_memory_units();

        g_mutex_lock(&state_lock);
        if (frame_state != FRAME_REQUESTED) {
            g_cond_wait_until(&state_cond, &state_lock,
                              g_get_monotonic_time() + 10000);
        }
        bool requested = frame_state == FRAME_REQUESTED;
        g_mutex_unlock(&state_lock);

        if (requested) {
            XemuLibretroFrame f;
            bool valid = xemu_libretro_video_render(&f);

            g_mutex_lock(&state_lock);
            frame = f;
            frame_valid = valid;
            frame_state = FRAME_READY;
            g_cond_broadcast(&state_cond);
            g_mutex_unlock(&state_lock);
        }
    }

    set_core_state(CORE_STOPPED);
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Configuration                                                            */

static const char *get_variable(const char *key)
{
    struct retro_variable var = { key, NULL };
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        return var.value;
    }
    return NULL;
}

static bool variable_is(const char *key, const char *value, bool def)
{
    const char *v = get_variable(key);
    return v ? !strcmp(v, value) : def;
}

static int get_scale_variable(void)
{
    const char *v = get_variable("xemu_resolution_scale");
    int scale = v ? atoi(v) : 1;
    return CLAMP(scale, 1, 8);
}

/* Runtime-changeable options */
static void apply_variables(bool startup)
{
    g_config.display.filtering =
        variable_is("xemu_filtering", "nearest", false) ?
            CONFIG_DISPLAY_FILTERING_NEAREST :
            CONFIG_DISPLAY_FILTERING_LINEAR;

    g_config.audio.hrtf = variable_is("xemu_hrtf", "enabled", true);
#ifdef __ANDROID__
    bool linear_default = true;
#else
    bool linear_default = false;
#endif
    g_config.audio.vp.resampler =
        variable_is("xemu_audio_resampler", "linear", linear_default) ?
            CONFIG_AUDIO_VP_RESAMPLER_LINEAR :
            CONFIG_AUDIO_VP_RESAMPLER_SINC;

    const char *aspect = get_variable("xemu_aspect_ratio");
    int mode = !g_strcmp0(aspect, "4:3")  ? ASPECT_4_3 :
               !g_strcmp0(aspect, "16:9") ? ASPECT_16_9 :
                                            ASPECT_AUTO;
    if (mode != aspect_mode) {
        aspect_mode = mode;
        geom_dirty = true;
    }

    const char *save_dir = NULL;
    environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &save_dir);
    for (int port = 0; port < XEMU_LIBRETRO_NUM_PORTS; port++) {
        for (int slot = 0; slot < XEMU_LIBRETRO_NUM_SLOTS; slot++) {
            /* Slot A had no suffix when it was the only one */
            const char *suffix = slot ? "b" : "";
            char key[40];
            snprintf(key, sizeof(key), "xemu_memory_unit_port%d%s", port + 1,
                     suffix);

            char *path = NULL;
            if (save_dir && *save_dir && variable_is(key, "enabled", false)) {
                char *dir = machine_save_dir(save_dir);
                char *name = g_strdup_printf("memory_unit_port%d%s.img",
                                             port + 1, suffix);
                g_mkdir_with_parents(dir, 0755);
                path = g_build_filename(dir, name, NULL);
                g_free(name);
                g_free(dir);
            }
            xemu_libretro_input_set_memory_unit(port, slot, path);
            g_free(path);
        }
    }

    /*
     * A frontend that manages the images pulls a unit by disabling it and
     * then takes the file, so have the ports brought in line, which closes
     * the image of a unit that goes, before returning.
     */
    g_mutex_lock(&state_lock);
    cmd_sync_ports = true;
    unsigned ticket = ++cmds_posted;
    g_cond_broadcast(&state_cond);
    int64_t deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
    while (!det_mode && !startup && core_state == CORE_RUNNING &&
           (int)(cmds_done - ticket) < 0) {
        if (!g_cond_wait_until(&state_cond, &state_lock, deadline)) {
            break;
        }
    }
    bool now = det_mode && !startup && core_state == CORE_RUNNING;
    g_mutex_unlock(&state_lock);
    if (now) {
        process_commands();
    }

    int scale = get_scale_variable();
    if (scale != surface_scale || startup) {
        surface_scale = scale;
        xemu_libretro_video_set_scale(scale, MAX(1920, BASE_WIDTH * scale),
                                      MAX(1080, BASE_HEIGHT * scale));
        if (startup) {
            g_config.display.quality.surface_scale = scale;
        } else {
            g_mutex_lock(&state_lock);
            cmd_scale = scale;
            g_mutex_unlock(&state_lock);
        }
    }
}

static char *find_file(const char *dirs[], const char *names[],
                       const char *suffix, int64_t sizes[])
{
    for (int d = 0; dirs[d]; d++) {
        for (int n = 0; names && names[n]; n++) {
            char *path = g_build_filename(dirs[d], names[n], NULL);
            if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
                return path;
            }
            g_free(path);
        }
    }

    /* Not under a well known name: take anything that looks right */
    for (int d = 0; dirs[d]; d++) {
        GDir *dir = g_dir_open(dirs[d], 0, NULL);
        if (!dir) {
            continue;
        }
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            char *lower = g_ascii_strdown(name, -1);
            bool match = g_str_has_suffix(lower, suffix);
            g_free(lower);
            if (!match) {
                continue;
            }

            char *path = g_build_filename(dirs[d], name, NULL);
            GStatBuf st;
            bool ok = g_stat(path, &st) == 0 && S_ISREG(st.st_mode);
            if (ok && sizes) {
                ok = false;
                for (int s = 0; sizes[s]; s++) {
                    ok |= st.st_size == sizes[s];
                }
            }
            if (ok) {
                g_dir_close(dir);
                return path;
            }
            g_free(path);
        }
        g_dir_close(dir);
    }

    return NULL;
}

static bool copy_file(const char *src, const char *dst)
{
    FILE *in = qemu_fopen(src, "rb");
    if (!in) {
        return false;
    }

    /* Under another name until it is complete */
    char *tmp = g_strconcat(dst, ".part", NULL);
    FILE *out = qemu_fopen(tmp, "wb");
    bool ok = out != NULL;

    size_t len;
    char *buf = g_malloc(1024 * 1024);
    while (ok && (len = fread(buf, 1, 1024 * 1024, in)) > 0) {
        ok = fwrite(buf, 1, len, out) == len;
    }
    g_free(buf);

    ok = ok && !ferror(in);
    fclose(in);
    if (out) {
        ok = fclose(out) == 0 && ok;
    }
    ok = ok && g_rename(tmp, dst) == 0;
    if (!ok) {
        g_remove(tmp);
    }
    g_free(tmp);
    return ok;
}

/*
 * The machine writes to its hard disk image and EEPROM, which makes them save
 * data. They are kept in the save directory, starting out as a copy of what is
 * in the system directory. Returns the path to use, or NULL to use @src.
 */
static char *get_save_copy(const char *src, const char *name)
{
    const char *save_dir = NULL;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &save_dir) ||
        !save_dir || !*save_dir) {
        return NULL;
    }

    char *dir = machine_save_dir(save_dir);
    char *dst = g_build_filename(dir, name, NULL);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);

    if (g_file_test(dst, G_FILE_TEST_IS_REGULAR)) {
        return dst;
    }
    if (!src) {
        /* Created there by the machine */
        return dst;
    }

    xemu_libretro_log(RETRO_LOG_INFO, "Copying %s to %s\n", src, dst);
    if (!copy_file(src, dst)) {
        xemu_libretro_log(RETRO_LOG_WARN, "Failed to copy %s to %s, using it "
                          "in place\n", src, dst);
        g_free(dst);
        return NULL;
    }
    return dst;
}

static void show_message(const char *msg)
{
    struct retro_message m = { msg, 600 };
    xemu_libretro_log(RETRO_LOG_ERROR, "%s\n", msg);
    environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &m);
}

static bool configure(const char *game_path)
{
    const char *system_dir = NULL;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) ||
        !system_dir || !*system_dir) {
        show_message("xemu: the frontend did not provide a system directory");
        return false;
    }

    /* Some frontends already hand every core a system directory of its own */
    char *system_name = g_path_get_basename(system_dir);
    char *xemu_dir = !g_ascii_strcasecmp(system_name, "xemu") ?
                         g_strdup(system_dir) :
                         g_build_filename(system_dir, "xemu", NULL);
    g_free(system_name);
    g_mkdir_with_parents(xemu_dir, 0755);

    /* The shader cache and the optional xemu.toml live here */
    char *base_path = g_strconcat(xemu_dir, G_DIR_SEPARATOR_S, NULL);
    xemu_settings_set_base_path(base_path);
    g_free(base_path);

    if (!xemu_settings_load()) {
        xemu_libretro_log(RETRO_LOG_WARN, "%s",
                          xemu_settings_get_error_message());
    }

    const char *dirs[] = { xemu_dir, system_dir, NULL };

    const char *bootrom_names[] = { "mcpx_1.0.bin", "mcpx.bin", NULL };
    int64_t bootrom_sizes[] = { 512, 0 };
    const char *flashrom_names[] = {
        "Complex_4627v1.03.bin", "Complex_4627.bin", "complex_4627.bin",
        "xbox_bios.bin", "bios.bin", NULL
    };
    int64_t flashrom_sizes[] = { 256 * 1024, 1024 * 1024, 0 };
    const char *hdd_names[] = { "xbox_hdd.qcow2", NULL };
    const char *eeprom_names[] = { "xbox_eeprom.bin", "eeprom.bin", NULL };
    int64_t eeprom_sizes[] = { 256, 0 };

    if (!g_file_test(g_config.sys.files.bootrom_path, G_FILE_TEST_IS_REGULAR)) {
        char *path = find_file(dirs, bootrom_names, ".bin", bootrom_sizes);
        xemu_settings_set_string(&g_config.sys.files.bootrom_path,
                                 path ?: "");
        g_free(path);
    }
    if (!g_file_test(g_config.sys.files.flashrom_path,
                     G_FILE_TEST_IS_REGULAR)) {
        char *path = find_file(dirs, flashrom_names, ".bin", flashrom_sizes);
        xemu_settings_set_string(&g_config.sys.files.flashrom_path,
                                 path ?: "");
        g_free(path);
    }
    /* Paths from an xemu.toml are used as they are */
    bool in_place = variable_is("xemu_hdd_location", "system", false);
    if (machine_console > 1 && in_place) {
        /* Console 1 may have them open: every other one has copies */
        xemu_libretro_log(RETRO_LOG_WARN, "Console %d keeps its own hard "
                          "disk in the save directory\n", machine_console);
        in_place = false;
    }
    if (!g_file_test(g_config.sys.files.hdd_path, G_FILE_TEST_IS_REGULAR)) {
        char *path = find_file(dirs, hdd_names, ".qcow2", NULL);
        char *copy = in_place ? NULL : get_save_copy(path, hdd_names[0]);
        if (copy && !path && !g_file_test(copy, G_FILE_TEST_IS_REGULAR)) {
            /* Unlike the EEPROM, nothing creates a hard disk image */
            g_free(copy);
            copy = NULL;
        }
        xemu_settings_set_string(&g_config.sys.files.hdd_path,
                                 copy ?: path ?: "");
        g_free(copy);
        g_free(path);
    }

    if (!g_file_test(g_config.sys.files.eeprom_path, G_FILE_TEST_IS_REGULAR)) {
        /* Generated on first start when there is none */
        char *path = find_file(dirs, eeprom_names, "eeprom.bin", eeprom_sizes);
        if (machine_console > 1) {
            /*
             * A copy would carry console 1's MAC address, and two consoles
             * with one address cannot talk on a network: this one gets an
             * EEPROM generated for it, with a MAC and a serial of its own.
             */
            g_free(path);
            path = NULL;
        }
        char *copy = in_place ? NULL : get_save_copy(path, eeprom_names[0]);
        if (!copy && !path) {
            path = g_build_filename(xemu_dir, eeprom_names[0], NULL);
        }
        xemu_settings_set_string(&g_config.sys.files.eeprom_path,
                                 copy ?: path);
        g_free(copy);
        g_free(path);
    }

    xemu_libretro_log(RETRO_LOG_INFO, "MCPX boot ROM: %s\n",
                      g_config.sys.files.bootrom_path);
    xemu_libretro_log(RETRO_LOG_INFO, "Flash ROM: %s\n",
                      g_config.sys.files.flashrom_path);
    xemu_libretro_log(RETRO_LOG_INFO, "Hard disk: %s\n",
                      g_config.sys.files.hdd_path);

    /* QEMU exits the process on a missing BIOS, so catch that here */
    char *msg = NULL;
    if (!*g_config.sys.files.flashrom_path) {
        msg = g_strdup_printf("xemu: flash ROM / BIOS (e.g. "
                              "Complex_4627v1.03.bin) not found in %s",
                              xemu_dir);
    }
    /* Not needed by every BIOS or every program, so only complain */
    if (!*g_config.sys.files.bootrom_path) {
        xemu_libretro_log(RETRO_LOG_WARN, "MCPX boot ROM (mcpx_1.0.bin) not "
                          "found in %s\n", xemu_dir);
    }
    if (!*g_config.sys.files.hdd_path) {
        xemu_libretro_log(RETRO_LOG_WARN, "Hard disk image (xbox_hdd.qcow2) "
                          "not found in %s\n", xemu_dir);
    }
    g_free(xemu_dir);
    if (msg) {
        show_message(msg);
        g_free(msg);
        return false;
    }

    xemu_settings_set_string(&g_config.sys.files.dvd_path, game_path ?: "");

    g_config.general.show_welcome = false;
    g_config.general.updates.check = false;
    g_config.general.skip_boot_anim =
        variable_is("xemu_skip_boot_anim", "enabled", false);
#ifdef CONFIG_OPENGL
    g_config.display.renderer = variable_is("xemu_renderer", "vulkan", false) ?
                                    CONFIG_DISPLAY_RENDERER_VULKAN :
                                    CONFIG_DISPLAY_RENDERER_OPENGL;
#else
    /* Builds without GL, such as Android, only have the one */
    g_config.display.renderer = CONFIG_DISPLAY_RENDERER_VULKAN;
#endif
    g_config.sys.mem_limit = variable_is("xemu_memory", "128 MiB", false) ?
                                 CONFIG_SYS_MEM_LIMIT_128 :
                                 CONFIG_SYS_MEM_LIMIT_64;
    g_config.perf.hard_fpu = variable_is("xemu_hard_fpu", "enabled", true);
    g_config.perf.cache_shaders =
        variable_is("xemu_cache_shaders", "enabled", true);
    g_config.audio.use_dsp = variable_is("xemu_use_dsp", "enabled", false);
    g_config.audio.use_dsp_jit = variable_is("xemu_dsp_engine", "jit", true);

    const char *avpack = get_variable("xemu_avpack");
    static const struct {
        const char *name;
        CONFIG_SYS_AVPACK value;
    } avpacks[] = {
        { "hdtv", CONFIG_SYS_AVPACK_HDTV },
        { "composite", CONFIG_SYS_AVPACK_COMPOSITE },
        { "svideo", CONFIG_SYS_AVPACK_SVIDEO },
        { "scart", CONFIG_SYS_AVPACK_SCART },
        { "vga", CONFIG_SYS_AVPACK_VGA },
        { "rfu", CONFIG_SYS_AVPACK_RFU },
    };
    for (int i = 0; avpack && i < ARRAY_SIZE(avpacks); i++) {
        if (!strcmp(avpack, avpacks[i].name)) {
            g_config.sys.avpack = avpacks[i].value;
        }
    }

    apply_variables(true);
    return true;
}

/*
 * Frontends load a core more than once: to query it, or as a copy of the file
 * for every instance they create. Each copy is a module with globals and a
 * QEMU of its own, and any of them can run a machine. But a machine holds its
 * console's disk images open and cannot be torn down, so the machines are
 * found through a registry, by console: a module loading content drives the
 * machine of that console wherever it runs, parked since an earlier game,
 * and creates one only when the console has none. Several consoles run at
 * once, each in the module that created it.
 *
 * So a module plays two parts. It is the front for the frontend instance
 * that loaded it, which keeps that instance's callbacks (front_*) and the
 * machine it drives (bound), and it may host a machine that some instance
 * drives, which uses the callbacks that instance handed it (environ_cb, ...).
 * The registry lives in the module loaded first; its address is left in the
 * environment, the one thing all of the modules share.
 */
#define REGISTRY_ENV_VAR "XEMU_LIBRETRO_MACHINES"
#define REGISTRY_VERSION 2

typedef struct XemuLibretroApi {
    void (*set_environment)(retro_environment_t);
    void (*set_video_refresh)(retro_video_refresh_t);
    void (*set_audio_sample)(retro_audio_sample_t);
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
    void (*set_input_poll)(retro_input_poll_t);
    void (*set_input_state)(retro_input_state_t);
    void (*init)(void);
    void (*get_system_av_info)(struct retro_system_av_info *);
    void (*set_controller_port_device)(unsigned, unsigned);
    void (*reset)(void);
    bool (*load)(const char *game_path, int console);
    void (*unload)(void);
    void (*run)(void);
    size_t (*serialize_size)(void);
    bool (*serialize)(void *data, size_t size);
    bool (*unserialize)(const void *data, size_t size);
} XemuLibretroApi;

typedef struct MachineRegistry {
    int lock;
    /* The module whose machine is console i + 1 */
    const XemuLibretroApi *machine[MAX_CONSOLES];
    /* The module whose frontend instance has content loaded on it */
    const XemuLibretroApi *driver[MAX_CONSOLES];
} MachineRegistry;

static void machine_set_environment(retro_environment_t cb);
static void machine_set_video_refresh(retro_video_refresh_t cb);
static void machine_set_audio_sample(retro_audio_sample_t cb);
static void machine_set_audio_sample_batch(retro_audio_sample_batch_t cb);
static void machine_set_input_poll(retro_input_poll_t cb);
static void machine_set_input_state(retro_input_state_t cb);
static void machine_init(void);
static void machine_get_system_av_info(struct retro_system_av_info *info);
static void machine_set_controller_port_device(unsigned port,
                                               unsigned device);
static void machine_reset(void);
static bool machine_load(const char *game_path, int console);
static void machine_unload(void);
static void machine_run(void);
static size_t machine_serialize_size(void);
static bool machine_serialize(void *data, size_t size);
static bool machine_unserialize(const void *data, size_t size);

/* This module's machine; its address also identifies the module */
static const XemuLibretroApi module_api = {
    machine_set_environment,
    machine_set_video_refresh,
    machine_set_audio_sample,
    machine_set_audio_sample_batch,
    machine_set_input_poll,
    machine_set_input_state,
    machine_init,
    machine_get_system_av_info,
    machine_set_controller_port_device,
    machine_reset,
    machine_load,
    machine_unload,
    machine_run,
    machine_serialize_size,
    machine_serialize,
    machine_unserialize,
};

static MachineRegistry own_registry;
static MachineRegistry *registry;

/* The front: what the frontend instance that loaded this module gave it */
static retro_environment_t front_environ_cb;
static retro_video_refresh_t front_video_cb;
static retro_audio_sample_t front_audio_cb;
static retro_audio_sample_batch_t front_audio_batch_cb;
static retro_input_poll_t front_input_poll_cb;
static retro_input_state_t front_input_state_cb;
static unsigned front_port_device[XEMU_LIBRETRO_NUM_PORTS];
static bool front_port_set[XEMU_LIBRETRO_NUM_PORTS];
static const XemuLibretroApi *bound;
static int bound_console;

static void find_registry(void)
{
    /* Children of the frontend inherit the variable, hence the pid */
    const char *value = g_getenv(REGISTRY_ENV_VAR);
    int version, pid;
    void *shared;
    if (value && sscanf(value, "%d:%d:%p", &version, &pid, &shared) == 3 &&
        version == REGISTRY_VERSION && pid == getpid()) {
        registry = shared;
        return;
    }

    registry = &own_registry;
    char *mine = g_strdup_printf("%d:%d:%p", REGISTRY_VERSION, (int)getpid(),
                                 (void *)registry);
    g_setenv(REGISTRY_ENV_VAR, mine, TRUE);
    g_free(mine);
}

/* Held for a few instructions, by modules with no glib in common */
static void registry_lock(void)
{
    while (qatomic_cmpxchg(&registry->lock, 0, 1) != 0) {
        g_thread_yield();
    }
}

static void registry_unlock(void)
{
    qatomic_store_release(&registry->lock, 0);
}

/*
 * QEMU starts threads from constructors (RCU), and the machine outlives the
 * game, so the core must never be unmapped. This has to happen as the core
 * is loaded: frontends also load cores just to query them.
 */
static void __attribute__((constructor)) pin_module(void)
{
    find_registry();

#ifdef _WIN32
    HMODULE module;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_PIN,
                       (LPCWSTR)pin_module, &module);
#else
    Dl_info info;
    if (dladdr(pin_module, &info) && info.dli_fname) {
        dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE);
    }
#endif
}

/* ------------------------------------------------------------------------ */
/* libretro API                                                             */

RETRO_API unsigned retro_api_version(void)
{
    return RETRO_API_VERSION;
}

static void machine_set_environment(retro_environment_t cb)
{
    environ_cb = cb;
}

RETRO_API void retro_set_environment(retro_environment_t cb)
{
    front_environ_cb = cb;
    if (bound) {
        bound->set_environment(cb);
    }

    bool no_game = true;
    cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
    xemu_libretro_options_register(cb);

    static const struct retro_controller_description pads[] = {
        { "Xbox Controller", RETRO_DEVICE_JOYPAD },
        { "Xbox Controller S", DEVICE_CONTROLLER_S },
        { "None", RETRO_DEVICE_NONE },
    };
    static const struct retro_controller_info ports[] = {
        { pads, ARRAY_SIZE(pads) }, { pads, ARRAY_SIZE(pads) },
        { pads, ARRAY_SIZE(pads) }, { pads, ARRAY_SIZE(pads) },
        { NULL, 0 },
    };
    cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)ports);
}

static void machine_set_video_refresh(retro_video_refresh_t cb)
{
    video_cb = cb;
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb)
{
    front_video_cb = cb;
    if (bound) {
        bound->set_video_refresh(cb);
    }
}

static void machine_set_audio_sample(retro_audio_sample_t cb)
{
    audio_cb = cb;
}

RETRO_API void retro_set_audio_sample(retro_audio_sample_t cb)
{
    front_audio_cb = cb;
    if (bound) {
        bound->set_audio_sample(cb);
    }
}

static void machine_set_audio_sample_batch(retro_audio_sample_batch_t cb)
{
    audio_batch_cb = cb;
}

RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb)
{
    front_audio_batch_cb = cb;
    if (bound) {
        bound->set_audio_sample_batch(cb);
    }
}

static void machine_set_input_poll(retro_input_poll_t cb)
{
    input_poll_cb = cb;
}

RETRO_API void retro_set_input_poll(retro_input_poll_t cb)
{
    front_input_poll_cb = cb;
    if (bound) {
        bound->set_input_poll(cb);
    }
}

static void machine_set_input_state(retro_input_state_t cb)
{
    input_state_cb = cb;
}

RETRO_API void retro_set_input_state(retro_input_state_t cb)
{
    front_input_state_cb = cb;
    if (bound) {
        bound->set_input_state(cb);
    }
}

RETRO_API void retro_init(void)
{
}

static void machine_init(void)
{
    retro_thread = g_thread_self();

    struct retro_log_callback log;
    if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) {
        log_cb = log.log;
    }

    const char *log_path = g_getenv("XEMU_LIBRETRO_LOG");
    if (log_path && *log_path) {
        freopen(log_path, "a", stdout);
        freopen(log_path, "a", stderr);
        setvbuf(stdout, NULL, _IONBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
    }
}

RETRO_API void retro_deinit(void)
{
}

RETRO_API void retro_get_system_info(struct retro_system_info *info)
{
    memset(info, 0, sizeof(*info));
    info->library_name = "xemu";
    info->library_version = xemu_version;
    info->valid_extensions = "iso|xiso";
    info->need_fullpath = true;
    info->block_extract = true;
}

static void fill_geometry(struct retro_game_geometry *geom)
{
    geom->base_width = geom_width;
    geom->base_height = geom_height;
    geom->max_width = MAX(1920, BASE_WIDTH * surface_scale);
    geom->max_height = MAX(1080, BASE_HEIGHT * surface_scale);
    bool widescreen = aspect_mode == ASPECT_AUTO ? geom_widescreen :
                                                   aspect_mode == ASPECT_16_9;
    geom->aspect_ratio = widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info)
{
    (bound ?: &module_api)->get_system_av_info(info);
}

static void machine_get_system_av_info(struct retro_system_av_info *info)
{
    memset(info, 0, sizeof(*info));
    fill_geometry(&info->geometry);
    info->timing.fps = det_mode ? DET_FRAME_RATE : FRAME_RATE;
    info->timing.sample_rate = XEMU_LIBRETRO_AUDIO_RATE;
}

RETRO_API void retro_set_controller_port_device(unsigned port, unsigned device)
{
    if (port < XEMU_LIBRETRO_NUM_PORTS) {
        /* Handed to whichever machine this instance drives next */
        front_port_device[port] = device;
        front_port_set[port] = true;
    }
    if (bound) {
        bound->set_controller_port_device(port, device);
    }
}

static void machine_set_controller_port_device(unsigned port,
                                               unsigned device)
{
    if (port >= XEMU_LIBRETRO_NUM_PORTS) {
        return;
    }

    xemu_libretro_input_set_port_device(port, device != RETRO_DEVICE_NONE,
                                        device == DEVICE_CONTROLLER_S);

    g_mutex_lock(&state_lock);
    cmd_sync_ports = true;
    g_mutex_unlock(&state_lock);
}

RETRO_API void retro_reset(void)
{
    if (bound) {
        bound->reset();
    }
}

static void machine_reset(void)
{
    g_mutex_lock(&state_lock);
    cmd_reset = true;
    g_mutex_unlock(&state_lock);
    if (det_mode && game_loaded) {
        drop_state_cache();
        process_commands();
    }
}

static void set_input_descriptors(void)
{
    static const struct {
        unsigned device, index, id;
        const char *description;
    } map[] = {
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "A" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "B" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "X" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Y" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "D-Pad Up" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "D-Pad Down" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "D-Pad Left" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,
          "D-Pad Right" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Back" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "White" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Black" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Left Trigger" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Right Trigger" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,
          "Left Stick Button" },
        { RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,
          "Right Stick Button" },
        { RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
          RETRO_DEVICE_ID_ANALOG_X, "Left Stick X" },
        { RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
          RETRO_DEVICE_ID_ANALOG_Y, "Left Stick Y" },
        { RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
          RETRO_DEVICE_ID_ANALOG_X, "Right Stick X" },
        { RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
          RETRO_DEVICE_ID_ANALOG_Y, "Right Stick Y" },
    };
    static struct retro_input_descriptor
        desc[XEMU_LIBRETRO_NUM_PORTS * ARRAY_SIZE(map) + 1];

    int n = 0;
    for (int port = 0; port < XEMU_LIBRETRO_NUM_PORTS; port++) {
        for (int i = 0; i < ARRAY_SIZE(map); i++) {
            desc[n++] = (struct retro_input_descriptor){
                port, map[i].device, map[i].index, map[i].id,
                map[i].description
            };
        }
    }
    environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, desc);
}

static void front_message(const char *msg)
{
    struct retro_message m = { msg, 600 };
    if (front_environ_cb) {
        front_environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &m);
    }
}

static void front_log(int level, const char *msg)
{
    struct retro_log_callback log;
    if (front_environ_cb &&
        front_environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) {
        log.log((enum retro_log_level)level, "[xemu] %s\n", msg);
    } else {
        fprintf(stderr, "[xemu] %s\n", msg);
    }
}

static int front_console(void)
{
    struct retro_variable var = { "xemu_console", NULL };
    int console = 1;
    if (front_environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        console = atoi(var.value);
    }
    return CLAMP(console, 1, MAX_CONSOLES);
}

RETRO_API bool retro_load_game(const struct retro_game_info *game)
{
    const char *game_path = game ? game->path : NULL;
    if (game_path && !*game_path) {
        /* An empty tray, to a frontend that always passes a path */
        game_path = NULL;
    }

    if (bound) {
        /* Loaded again without an unload in between */
        retro_unload_game();
    }

    int console = front_console();
    int i = console - 1;
    const XemuLibretroApi *machine;
    bool busy = false, created = false, elsewhere = false;

    registry_lock();
    machine = registry->machine[i];
    if (registry->driver[i] && registry->driver[i] != &module_api) {
        busy = true;
    } else if (!machine && machine_console) {
        /* One machine to a module, and this one's is another console */
        elsewhere = true;
    } else {
        if (!machine) {
            machine = registry->machine[i] = &module_api;
            machine_console = console;
            created = true;
        }
        registry->driver[i] = &module_api;
    }
    registry_unlock();

    if (busy || elsewhere) {
        char *msg = busy ?
            g_strdup_printf("xemu: console %d is already running", console) :
            g_strdup_printf("xemu: this instance already ran console %d; "
                            "restart the frontend to start console %d here",
                            machine_console, console);
        front_log(RETRO_LOG_ERROR, msg);
        front_message(msg);
        g_free(msg);
        return false;
    }

    machine->set_environment(front_environ_cb);
    machine->set_video_refresh(front_video_cb);
    machine->set_audio_sample(front_audio_cb);
    machine->set_audio_sample_batch(front_audio_batch_cb);
    machine->set_input_poll(front_input_poll_cb);
    machine->set_input_state(front_input_state_cb);
    machine->init();
    for (unsigned port = 0; port < XEMU_LIBRETRO_NUM_PORTS; port++) {
        if (front_port_set[port]) {
            machine->set_controller_port_device(port, front_port_device[port]);
        }
    }

    if (!machine->load(game_path, console)) {
        registry_lock();
        registry->driver[i] = NULL;
        registry_unlock();
        return false;
    }

    bound = machine;
    bound_console = console;
    char *msg = g_strdup_printf("Console %d: %s machine, %s", console,
                                created ? "a new" :
                                machine == &module_api ? "this module's" :
                                "another module's",
                                game_path ?: "no disc");
    front_log(RETRO_LOG_WARN, msg);
    g_free(msg);
    return true;
}

static bool machine_load(const char *game_path, int console)
{
    retro_thread = g_thread_self();

    if (game_loaded) {
        /* The registry keeps a second instance off a busy machine */
        show_message("xemu: this console is already running");
        return false;
    }

    enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt)) {
        show_message("xemu: the frontend does not support XRGB8888");
        return false;
    }

    environ_cb(RETRO_ENVIRONMENT_GET_CAN_DUPE, &can_dupe);
    have_rumble =
        environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble_iface);
    set_input_descriptors();

    g_mutex_lock(&state_lock);
    int state = core_state;
    g_mutex_unlock(&state_lock);

    if (state == CORE_RUNNING) {
        /* The machine is parked from a previous game: swap discs and reboot */
        apply_variables(false);
        g_mutex_lock(&state_lock);
        g_free(cmd_load_disc);
        cmd_load_disc = game_path ? g_strdup(game_path) : NULL;
        cmd_eject = !game_path;
        cmd_pause = false;
        cmd_reset = true;
        cmd_resume = true;
        g_mutex_unlock(&state_lock);
        xemu_libretro_audio_reset();
        game_loaded = true;
        xemu_libretro_net_attach(environ_cb, det_mode);
        return true;
    } else if (state != CORE_STOPPED) {
        show_message("xemu: the emulator failed to start earlier; restart "
                     "the frontend to try again");
        return false;
    }

    setlocale(LC_NUMERIC, "C");

    machine_console = console;
    if (!configure(game_path)) {
        return false;
    }
    det_mode = variable_is("xemu_deterministic", "enabled", false);
    if (det_mode) {
        /*
         * The host's FPU keeps x87 registers in its own form, so that one
         * the guest has emptied holds what the host left there
         */
        g_config.perf.hard_fpu = false;
    }
    if (det_mode) {
        /* An EEPROM generated for this console is the same in every run */
        xbox_eeprom_seed = 0x58424f58 + machine_console;
    }

    core_state = CORE_STARTING;
    qemu_thread_create(&core_thread, "xemu-libretro", core_thread_fn, NULL,
                       QEMU_THREAD_DETACHED);

    g_mutex_lock(&state_lock);
    int64_t deadline = g_get_monotonic_time() + START_TIMEOUT_US;
    while (core_state == CORE_STARTING) {
        if (!g_cond_wait_until(&state_cond, &state_lock, deadline)) {
            break;
        }
    }
    state = core_state;
    g_mutex_unlock(&state_lock);

    if (state != CORE_RUNNING) {
        show_message("xemu: failed to start the emulator");
        return false;
    }

    game_loaded = true;
    xemu_libretro_net_attach(environ_cb, det_mode);
    return true;
}

RETRO_API bool retro_load_game_special(unsigned type,
                                       const struct retro_game_info *info,
                                       size_t num)
{
    return false;
}

RETRO_API void retro_unload_game(void)
{
    if (!bound) {
        return;
    }
    bound->unload();

    registry_lock();
    if (registry->driver[bound_console - 1] == &module_api) {
        registry->driver[bound_console - 1] = NULL;
    }
    registry_unlock();
    bound = NULL;
    bound_console = 0;
}

static void machine_unload(void)
{
    if (!game_loaded) {
        return;
    }
    game_loaded = false;

    /* Off the network before the machine stops answering it */
    xemu_libretro_net_detach();

    /*
     * Park the machine. Stopping it also flushes the disk images, so wait
     * for that: the frontend is free to exit the process right after this.
     */
    g_mutex_lock(&state_lock);
    cmd_pause = true;
    cmd_resume = false;
    cmd_eject = true;
    unsigned ticket = ++cmds_posted;
    g_cond_broadcast(&state_cond);
    if (det_mode) {
        g_mutex_unlock(&state_lock);
        process_commands();
        g_mutex_lock(&state_lock);
    }

    int64_t deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    while (core_state == CORE_RUNNING && (int)(cmds_done - ticket) < 0) {
        if (!g_cond_wait_until(&state_cond, &state_lock, deadline)) {
            xemu_libretro_log(RETRO_LOG_WARN,
                              "Timed out waiting for the machine to stop\n");
            break;
        }
    }
    g_mutex_unlock(&state_lock);
}

static int16_t analog_button(unsigned port, unsigned id)
{
    int16_t v = input_state_cb(port, RETRO_DEVICE_ANALOG,
                               RETRO_DEVICE_INDEX_ANALOG_BUTTON, id);
    if (v == 0 && input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, id)) {
        v = 0x7fff;
    }
    return v;
}

static void poll_input(void)
{
    static const struct {
        unsigned id;
        uint16_t mask;
    } buttons[] = {
        { RETRO_DEVICE_ID_JOYPAD_B, CONTROLLER_BUTTON_A },
        { RETRO_DEVICE_ID_JOYPAD_A, CONTROLLER_BUTTON_B },
        { RETRO_DEVICE_ID_JOYPAD_Y, CONTROLLER_BUTTON_X },
        { RETRO_DEVICE_ID_JOYPAD_X, CONTROLLER_BUTTON_Y },
        { RETRO_DEVICE_ID_JOYPAD_LEFT, CONTROLLER_BUTTON_DPAD_LEFT },
        { RETRO_DEVICE_ID_JOYPAD_UP, CONTROLLER_BUTTON_DPAD_UP },
        { RETRO_DEVICE_ID_JOYPAD_RIGHT, CONTROLLER_BUTTON_DPAD_RIGHT },
        { RETRO_DEVICE_ID_JOYPAD_DOWN, CONTROLLER_BUTTON_DPAD_DOWN },
        { RETRO_DEVICE_ID_JOYPAD_SELECT, CONTROLLER_BUTTON_BACK },
        { RETRO_DEVICE_ID_JOYPAD_START, CONTROLLER_BUTTON_START },
        { RETRO_DEVICE_ID_JOYPAD_L, CONTROLLER_BUTTON_WHITE },
        { RETRO_DEVICE_ID_JOYPAD_R, CONTROLLER_BUTTON_BLACK },
        { RETRO_DEVICE_ID_JOYPAD_L3, CONTROLLER_BUTTON_LSTICK },
        { RETRO_DEVICE_ID_JOYPAD_R3, CONTROLLER_BUTTON_RSTICK },
    };

    input_poll_cb();

    for (unsigned port = 0; port < XEMU_LIBRETRO_NUM_PORTS; port++) {
        XemuLibretroPadState pad = { 0 };

        for (int i = 0; i < ARRAY_SIZE(buttons); i++) {
            if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, buttons[i].id)) {
                pad.buttons |= buttons[i].mask;
            }
        }

        pad.axis[CONTROLLER_AXIS_LTRIG] =
            analog_button(port, RETRO_DEVICE_ID_JOYPAD_L2);
        pad.axis[CONTROLLER_AXIS_RTRIG] =
            analog_button(port, RETRO_DEVICE_ID_JOYPAD_R2);

        /* libretro has +Y pointing down, the Xbox pad has it pointing up */
        int x, y;
        x = input_state_cb(port, RETRO_DEVICE_ANALOG,
                           RETRO_DEVICE_INDEX_ANALOG_LEFT,
                           RETRO_DEVICE_ID_ANALOG_X);
        y = input_state_cb(port, RETRO_DEVICE_ANALOG,
                           RETRO_DEVICE_INDEX_ANALOG_LEFT,
                           RETRO_DEVICE_ID_ANALOG_Y);
        pad.axis[CONTROLLER_AXIS_LSTICK_X] = x;
        pad.axis[CONTROLLER_AXIS_LSTICK_Y] = -1 - y;
        x = input_state_cb(port, RETRO_DEVICE_ANALOG,
                           RETRO_DEVICE_INDEX_ANALOG_RIGHT,
                           RETRO_DEVICE_ID_ANALOG_X);
        y = input_state_cb(port, RETRO_DEVICE_ANALOG,
                           RETRO_DEVICE_INDEX_ANALOG_RIGHT,
                           RETRO_DEVICE_ID_ANALOG_Y);
        pad.axis[CONTROLLER_AXIS_RSTICK_X] = x;
        pad.axis[CONTROLLER_AXIS_RSTICK_Y] = -1 - y;

        xemu_libretro_input_set_pad_state(port, &pad);

        uint16_t left, right;
        if (have_rumble &&
            xemu_libretro_input_get_rumble(port, &left, &right)) {
            rumble_iface.set_rumble_state(port, RETRO_RUMBLE_STRONG, left);
            rumble_iface.set_rumble_state(port, RETRO_RUMBLE_WEAK, right);
        }
    }
}

/*
 * How evenly the game presents, for XEMU_LIBRETRO_PACE: the intervals between
 * the guest's flips, between new frames reaching the frontend, and between
 * retro_run() calls, summarised every PACE_REPORT_US. A hitch is an interval
 * over half as long again as the median.
 */
#define PACE_REPORT_US (10 * G_USEC_PER_SEC)
#define PACE_MAX_SAMPLES 4096

typedef struct PaceSeries {
    int64_t last;
    int n;
    int64_t v[PACE_MAX_SAMPLES];
} PaceSeries;

static void pace_add(PaceSeries *p, int64_t t)
{
    if (p->last && p->n < PACE_MAX_SAMPLES) {
        p->v[p->n++] = t - p->last;
    }
    p->last = t;
}

/* A duration rather than the time of an event */
static void pace_value(PaceSeries *p, int64_t v)
{
    if (p->n < PACE_MAX_SAMPLES) {
        p->v[p->n++] = v;
    }
}

static int pace_cmp(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

static void pace_describe(GString *out, const char *name, PaceSeries *p)
{
    if (p->n < 2) {
        g_string_append_printf(out, " %s: -", name);
        p->n = 0;
        return;
    }
    qsort(p->v, p->n, sizeof(p->v[0]), pace_cmp);
    int64_t median = p->v[p->n / 2];
    int hitches = 0;
    for (int i = 0; i < p->n; i++) {
        hitches += p->v[i] * 2 > median * 3;
    }
    g_string_append_printf(out, " %s: n=%d med=%.1f p99=%.1f max=%.1f ms "
                           "hitches=%d", name, p->n, median / 1e6,
                           p->v[p->n * 99 / 100] / 1e6, p->v[p->n - 1] / 1e6,
                           hitches);
    p->n = 0;
}

static uint64_t prof_total(enum NV2A_PROF_COUNTERS_ENUM cnt)
{
    return qatomic_read(&g_nv2a_stats.totals[cnt]);
}

static void pace_run(bool have_frame, int64_t wait_ns)
{
    static int enabled = -1;
    static PaceSeries flips, frames, runs, waits;
    static unsigned int flip_seen;
    static int64_t next_report;
    /* Shader compiles: in the window, and inside a frame that came late */
    static uint64_t compiles_at_report, compiles_at_frame;
    static int late_frames, late_with_compile;
    /* What else the GPU did inside the late frames */
    static uint64_t tex_at_frame, surf_at_frame, late_tex, late_surf;
    /* The surface work by kind: create, download, upload, to a texture */
    static const enum NV2A_PROF_COUNTERS_ENUM surf_kinds[] = {
        NV2A_PROF_SURF_CREATE, NV2A_PROF_SURF_DOWNLOAD, NV2A_PROF_SURF_UPLOAD,
        NV2A_PROF_SURF_TO_TEX,
    };
    static uint64_t kind_at_frame[ARRAY_SIZE(surf_kinds)];

    if (enabled < 0) {
        enabled = g_getenv("XEMU_LIBRETRO_PACE") != NULL;
    }
    if (!enabled) {
        return;
    }

    int64_t now = g_get_monotonic_time() * 1000;
    pace_add(&runs, now);
    pace_value(&waits, wait_ns);
    int64_t times[256];
    unsigned int next = nv2a_get_flips(flip_seen, times, ARRAY_SIZE(times));
    uint64_t compiles = prof_total(NV2A_PROF_SHADER_GEN) +
                        prof_total(NV2A_PROF_PIPELINE_GEN);
    uint64_t tex = prof_total(NV2A_PROF_TEX_UPLOAD);
    uint64_t surf = prof_total(NV2A_PROF_SURF_CREATE) +
                    prof_total(NV2A_PROF_SURF_DOWNLOAD) +
                    prof_total(NV2A_PROF_SURF_UPLOAD);
    /* A frame rendered after a flip this frontend has not been shown yet */
    if (have_frame && next != flip_seen) {
        if (frames.last && now - frames.last > 50 * SCALE_MS) {
            late_frames++;
            late_with_compile += compiles != compiles_at_frame;
            late_tex += tex - tex_at_frame;
            late_surf += surf - surf_at_frame;
            /*
             * One line each, on the process's clock, so that two consoles'
             * stalls can be lined up: started together, or each its own
             */
            if (late_frames <= 20) {
                uint64_t k[ARRAY_SIZE(surf_kinds)];
                for (int i = 0; i < ARRAY_SIZE(surf_kinds); i++) {
                    k[i] = prof_total(surf_kinds[i]) - kind_at_frame[i];
                }
                xemu_libretro_log(RETRO_LOG_WARN,
                                  "[Pace] console %d late frame %.0f ms "
                                  "from %.3f to %.3f s: compiles +%" PRIu64
                                  " textures +%" PRIu64 " surfaces +%" PRIu64
                                  " (created %" PRIu64 " downloaded %" PRIu64
                                  " uploaded %" PRIu64 " to texture %" PRIu64
                                  ")\n", machine_console,
                                  (now - frames.last) / 1e6,
                                  frames.last / 1e9, now / 1e9,
                                  compiles - compiles_at_frame,
                                  tex - tex_at_frame, surf - surf_at_frame,
                                  k[0], k[1], k[2], k[3]);
            }
        }
        compiles_at_frame = compiles;
        tex_at_frame = tex;
        surf_at_frame = surf;
        for (int i = 0; i < ARRAY_SIZE(surf_kinds); i++) {
            kind_at_frame[i] = prof_total(surf_kinds[i]);
        }
        pace_add(&frames, now);
    }
    for (unsigned int i = 0; i < next - flip_seen; i++) {
        pace_add(&flips, times[i]);
    }
    flip_seen = next;

    if (now / 1000 >= next_report) {
        if (next_report) {
            GString *line = g_string_new("[Pace] console");
            g_string_append_printf(line, " %d", machine_console);
            pace_describe(line, "flips", &flips);
            pace_describe(line, "frames", &frames);
            pace_describe(line, "runs", &runs);
            pace_describe(line, "waits", &waits);
            g_string_append_printf(line, " compiles=%" PRIu64
                                   " (in %d of %d frames over 50 ms;"
                                   " their textures %" PRIu64 " surfaces %"
                                   PRIu64 ") clock_vblanks=%u",
                                   compiles - compiles_at_report,
                                   late_with_compile, late_frames, late_tex,
                                   late_surf, qatomic_xchg(&clock_vblanks, 0));
            late_frames = late_with_compile = 0;
            late_tex = late_surf = 0;
            xemu_libretro_log(RETRO_LOG_WARN, "%s\n", line->str);
            g_string_free(line, TRUE);
        }
        next_report = now / 1000 + PACE_REPORT_US;
        compiles_at_report = compiles;
    }
}

/*
 * Deterministic mode: run the guest for one frame's span. The vCPU stops at
 * each limit, an instruction past it at most (the next frame starts from the
 * frame edge, which carries that over), with the timers due there run.
 */
static void det_run_span(void)
{
    int64_t end = frame_edge + FRAME_SPAN_NS;

    drop_state_cache();

    g_mutex_lock(&state_lock);
    bool pending = cmd_reset || cmd_sync_ports || cmd_scale || cmd_pause ||
                   cmd_resume || cmd_eject || cmd_load_disc;
    g_mutex_unlock(&state_lock);
    if (pending) {
        process_commands();
    }

    /* Never past a grant: run to it, advance, and on to the frame's end */
    xemu_libretro_net_frame_start(frame_edge, end);
    int64_t at = frame_edge;
    for (;;) {
        int64_t limit = MIN(end, xemu_libretro_net_grant());
        icount_run_until(limit);
        at = limit;
        if (at >= end) {
            break;
        }
        xemu_libretro_net_advance(at, end);
    }
    xemu_libretro_net_frame_end(end);
    frame_edge = end;
}

RETRO_API void retro_run(void)
{
    if (bound) {
        bound->run();
    }
}

static void machine_run(void)
{
    retro_thread = g_thread_self();

    bool updated = false;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) &&
        updated) {
        apply_variables(false);
    }

    poll_input();
    xemu_libretro_flush_messages(environ_cb);

    if (det_mode) {
        det_run_span();
    }

    /* Ask the core thread for a frame and give it a moment to deliver */
    XemuLibretroFrame f = { 0 };
    bool have_frame = false;

    int64_t asked = g_get_monotonic_time();
    g_mutex_lock(&state_lock);
    if (frame_state == FRAME_IDLE) {
        frame_state = FRAME_REQUESTED;
        g_cond_broadcast(&state_cond);
    }
    int64_t deadline = asked + FRAME_TIMEOUT_US;
    while (frame_state != FRAME_READY) {
        if (det_mode) {
            /* The picture of this frame edge, however long it takes */
            g_cond_wait(&state_cond, &state_lock);
        } else if (!g_cond_wait_until(&state_cond, &state_lock, deadline)) {
            break;
        }
    }
    if (frame_state == FRAME_READY) {
        f = frame;
        have_frame = frame_valid;
        frame_state = FRAME_IDLE;
    }
    g_mutex_unlock(&state_lock);
    pace_run(have_frame, (g_get_monotonic_time() - asked) * 1000);

    /*
     * The core thread does not touch the frame buffer again before the next
     * request, which is only made above.
     */
    if (have_frame) {
        if (f.width != geom_width || f.height != geom_height ||
            f.widescreen != geom_widescreen || geom_dirty) {
            geom_dirty = false;
            geom_width = f.width;
            geom_height = f.height;
            geom_widescreen = f.widescreen;

            struct retro_game_geometry geom;
            fill_geometry(&geom);
            environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geom);
        }
        if (f.duplicate && can_dupe && !no_dupe) {
            video_cb(NULL, f.width, f.height, 0);
        } else {
            video_cb(f.data, f.width, f.height, f.pitch);
        }
    } else if (can_dupe && !no_dupe) {
        video_cb(NULL, geom_width, geom_height, 0);
    } else {
        static uint32_t *blank;
        static size_t blank_size;
        size_t size = (size_t)geom_width * geom_height * sizeof(uint32_t);
        if (size > blank_size) {
            blank = g_realloc(blank, size);
            memset(blank, 0, size);
            blank_size = size;
        }
        video_cb(blank, geom_width, geom_height,
                 geom_width * sizeof(uint32_t));
    }

    /*
     * The APU paces itself on how full its output queue is, as it would with
     * a sound card draining it, so take exactly one video frame of audio.
     */
    static int16_t audio_buf[AUDIO_FRAMES_PER_RUN * 2];
    static double audio_frames_owed;
    no_dupe = false;
    if (det_mode) {
        /* All the APU made in this frame's span, and nothing else */
        size_t n;
        while ((n = xemu_libretro_audio_pop(audio_buf, AUDIO_FRAMES_PER_RUN))) {
            if (audio_batch_cb) {
                audio_batch_cb(audio_buf, n);
            }
        }
        return;
    }
    audio_frames_owed += XEMU_LIBRETRO_AUDIO_RATE / FRAME_RATE;
    size_t want = MIN((size_t)audio_frames_owed, AUDIO_FRAMES_PER_RUN);
    audio_frames_owed -= want;
    size_t num_frames = xemu_libretro_audio_pop(audio_buf, want);
    if (num_frames && audio_batch_cb) {
        audio_batch_cb(audio_buf, num_frames);
    }

    post_vblank();
}

/*
 * Save states, in deterministic mode only: the machine as QEMU migrates it
 * (RAM, devices, the guest's clock), taken at a frame edge with the vCPU
 * parked, behind a header of the core's own.
 */
#define STATE_MAGIC 0x584c5253u /* "SRLX" */
#define STATE_VERSION 2

typedef struct StateHeader {
    uint32_t magic;
    uint32_t version;
    int64_t frame_edge;
    uint64_t machine_size;
    uint64_t link_size;
} StateHeader;

/* The machine's state at this frame edge, until it runs on */
static uint8_t *state_cache;
static size_t state_cache_size;
static GByteArray *link_cache;

static void drop_state_cache(void)
{
    g_free(state_cache);
    state_cache = NULL;
    state_cache_size = 0;
    if (link_cache) {
        g_byte_array_unref(link_cache);
        link_cache = NULL;
    }
}

static bool can_save_state(void)
{
    g_mutex_lock(&state_lock);
    bool ok = det_mode && game_loaded && core_state == CORE_RUNNING;
    g_mutex_unlock(&state_lock);
    return ok;
}

static bool build_state_cache(void)
{
    if (state_cache) {
        return true;
    }

    Error *err = NULL;
    xemu_main_loop_lock();
    RunState was = runstate_get();
    vm_stop(RUN_STATE_SAVE_VM);
    state_cache = qemu_save_state_to_buffer(&state_cache_size, &err);
    if (state_cache) {
        /*
         * And load it straight back: the machine keeps state of the host's
         * that no save holds (the GPU's caches and some of its registers'
         * copies, the sound resamplers), and it runs on from a save exactly
         * as from that save loaded only if it is, from here, that load.
         */
        Error *load_err = NULL;
        vm_stop(RUN_STATE_RESTORE_VM);
        if (!qemu_load_state_from_buffer(state_cache, state_cache_size,
                                         &load_err)) {
            xemu_libretro_log(RETRO_LOG_ERROR, "Could not load the state "
                              "just saved: %s\n", error_get_pretty(load_err));
            error_free(load_err);
        }
        no_dupe = true;
    }
    vm_resume(was);
    xemu_main_loop_unlock();

    if (!state_cache) {
        xemu_libretro_log(RETRO_LOG_ERROR, "Could not save the state: %s\n",
                          error_get_pretty(err));
        error_free(err);
        return false;
    }
    link_cache = xemu_libretro_net_save_state();
    return true;
}

static size_t state_size(void)
{
    return sizeof(StateHeader) + state_cache_size + link_cache->len;
}

static size_t machine_serialize_size(void)
{
    if (!can_save_state() || !build_state_cache()) {
        return 0;
    }
    return state_size();
}

static bool machine_serialize(void *data, size_t size)
{
    if (!can_save_state() || !build_state_cache() || size < state_size()) {
        return false;
    }

    StateHeader h = {
        .magic = STATE_MAGIC,
        .version = STATE_VERSION,
        .frame_edge = frame_edge,
        .machine_size = state_cache_size,
        .link_size = link_cache->len,
    };
    uint8_t *p = data;
    memcpy(p, &h, sizeof(h));
    memcpy(p + sizeof(h), state_cache, state_cache_size);
    memcpy(p + sizeof(h) + state_cache_size, link_cache->data, link_cache->len);
    memset(p + state_size(), 0, size - state_size());
    return true;
}

static bool machine_unserialize(const void *data, size_t size)
{
    StateHeader h;
    if (!can_save_state() || size < sizeof(h)) {
        return false;
    }
    memcpy(&h, data, sizeof(h));
    if (h.magic != STATE_MAGIC || h.version != STATE_VERSION ||
        h.machine_size > size - sizeof(h) ||
        h.link_size > size - sizeof(h) - h.machine_size) {
        xemu_libretro_log(RETRO_LOG_ERROR, "Not a state of this core\n");
        return false;
    }

    drop_state_cache();
    Error *err = NULL;
    xemu_main_loop_lock();
    vm_stop(RUN_STATE_RESTORE_VM);
    bool ok = qemu_load_state_from_buffer((const uint8_t *)data + sizeof(h),
                                          h.machine_size, &err);
    if (ok) {
        ok = xemu_libretro_net_load_state(
            (const uint8_t *)data + sizeof(h) + h.machine_size, h.link_size);
        if (!ok) {
            error_setg(&err, "the link's state is not valid");
        }
    }
    if (ok) {
        frame_edge = h.frame_edge;
        /* The vCPU goes no further than the edge the state was saved at */
        icount_set_run_limit(frame_edge);
        timer_mod(vblank_timer, frame_edge + FRAME_SPAN_NS);
    }
    vm_resume(RUN_STATE_RUNNING);
    xemu_main_loop_unlock();
    xemu_libretro_audio_reset();
    no_dupe = true;

    if (!ok) {
        xemu_libretro_log(RETRO_LOG_ERROR, "Could not load the state: %s\n",
                          error_get_pretty(err));
        error_free(err);
    }
    return ok;
}

RETRO_API size_t retro_serialize_size(void)
{
    return bound ? bound->serialize_size() : 0;
}

RETRO_API bool retro_serialize(void *data, size_t size)
{
    return bound ? bound->serialize(data, size) : false;
}

RETRO_API bool retro_unserialize(const void *data, size_t size)
{
    return bound ? bound->unserialize(data, size) : false;
}

RETRO_API void retro_cheat_reset(void)
{
}

RETRO_API void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
}

RETRO_API unsigned retro_get_region(void)
{
    return RETRO_REGION_NTSC;
}

RETRO_API void *retro_get_memory_data(unsigned id)
{
    return NULL;
}

RETRO_API size_t retro_get_memory_size(unsigned id)
{
    return 0;
}
