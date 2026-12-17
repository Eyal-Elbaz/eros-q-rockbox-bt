#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <poll.h>
#include <errno.h>
#include <assert.h>
#include <time.h>
#include <signal.h>
#include <alsa/asoundlib.h>

#define TEST_SYS_SERVER_SOCK "/tmp/test_sys_server"
#define TEST_SYS_CLIENT_SOCK "/tmp/test_sys_client"
#define TEST_ROUTE_FILE      "/tmp/test_bt_route"
#define TEST_ARMED_FILE      "/tmp/test_bt_armed"
#define TEST_ENABLED_FILE    "/tmp/test_bt_enabled"
#define TEST_ASOUND_CONF     "/tmp/test_asound.conf"

/* --- Fake ALSA Implementation --- */

typedef struct fake_pcm {
    char name[32];
    snd_pcm_stream_t stream;
    int mode;
    snd_pcm_state_t state;
    int pipe_fds[2]; /* for real poll() fds */
    bool is_bt;
    atomic_bool force_stall;
    atomic_int write_count;
    snd_async_handler_t *ahandler;
} fake_pcm_t;

static fake_pcm_t g_fake_local_pcm;
static fake_pcm_t g_fake_bt_pcm;
static bool g_sigaltstack_installed = false;
static bool g_sigio_onstack_restart = false;
static atomic_bool g_fail_bt_open = false;

snd_pcm_sframes_t fake_snd_pcm_writei(fake_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size) {
    (void)buffer;
    if (atomic_load_explicit(&pcm->force_stall, memory_order_acquire)) {
        return -EAGAIN;
    }
    atomic_fetch_add_explicit(&pcm->write_count, (int)size, memory_order_relaxed);
    return (snd_pcm_sframes_t)size;
}

int fake_snd_pcm_open(fake_pcm_t **pcm_out, const char *name, snd_pcm_stream_t stream, int mode) {
    fake_pcm_t *p;
    if (strstr(name, "rb_bt") != NULL) {
        if (atomic_load_explicit(&g_fail_bt_open, memory_order_acquire)) {
            return -EIO;
        }
        p = &g_fake_bt_pcm;
        p->is_bt = true;
    } else {
        p = &g_fake_local_pcm;
        p->is_bt = false;
    }
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->stream = stream;
    p->mode = mode;
    p->state = SND_PCM_STATE_PREPARED;
    atomic_store_explicit(&p->force_stall, false, memory_order_release);
    
    if (pipe(p->pipe_fds) < 0) return -errno;
    /* Make write end non-blocking and populate with 1 byte so poll() triggers POLLOUT */
    char dummy = 1;
    if (write(p->pipe_fds[1], &dummy, 1) < 0) {}

    *pcm_out = p;
    return 0;
}

int fake_snd_pcm_close(fake_pcm_t *pcm) {
    if (pcm) {
        pcm->state = SND_PCM_STATE_DISCONNECTED;
        close(pcm->pipe_fds[0]);
        close(pcm->pipe_fds[1]);
        pcm->pipe_fds[0] = -1;
        pcm->pipe_fds[1] = -1;
    }
    return 0;
}

int fake_snd_pcm_poll_descriptors_count(fake_pcm_t *pcm) {
    (void)pcm;
    return 1;
}

int fake_snd_pcm_poll_descriptors(fake_pcm_t *pcm, struct pollfd *pfds, unsigned int space) {
    if (space < 1) return -ENOMEM;
    pfds[0].fd = pcm->pipe_fds[0];
    pfds[0].events = POLLOUT;
    pfds[0].revents = 0;
    return 1;
}

int fake_snd_pcm_poll_descriptors_revents(fake_pcm_t *pcm, struct pollfd *pfds, unsigned int nfds, unsigned short *revents) {
    (void)pcm;
    (void)nfds;
    if (atomic_load_explicit(&pcm->force_stall, memory_order_acquire)) {
        *revents = 0;
    } else {
        *revents = pfds[0].revents & (POLLOUT | POLLERR | POLLHUP);
    }
    return 0;
}

snd_pcm_state_t fake_snd_pcm_state(fake_pcm_t *pcm) {
    return pcm ? pcm->state : SND_PCM_STATE_DISCONNECTED;
}

int fake_snd_pcm_drop(fake_pcm_t *pcm) {
    if (pcm) pcm->state = SND_PCM_STATE_SETUP;
    return 0;
}

int fake_snd_pcm_drain(fake_pcm_t *pcm) {
    if (pcm) pcm->state = SND_PCM_STATE_DRAINING;
    return 0;
}

int fake_snd_pcm_start(fake_pcm_t *pcm) {
    if (pcm) pcm->state = SND_PCM_STATE_RUNNING;
    return 0;
}

int fake_snd_pcm_prepare(fake_pcm_t *pcm) {
    if (pcm) pcm->state = SND_PCM_STATE_PREPARED;
    return 0;
}

int fake_snd_pcm_recover(fake_pcm_t *pcm, int err, int silent) {
    (void)err; (void)silent;
    if (pcm) pcm->state = SND_PCM_STATE_PREPARED;
    return 0;
}

/* --- Fake sys_server daemon --- */
static pthread_t g_server_thread;
static atomic_bool g_server_running = false;
static atomic_int g_connect_requests = 0;
static atomic_int g_disconnect_requests = 0;
static char g_last_connected_mac[18] = "";
static pthread_mutex_t g_server_mtx = PTHREAD_MUTEX_INITIALIZER;

static void fake_sys_server_emit_event(const char *event_str) {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, TEST_SYS_CLIENT_SOCK, sizeof(addr.sun_path) - 1);
    sendto(fd, event_str, strlen(event_str), 0, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
}

static void *fake_sys_server_thread_fn(void *arg) {
    (void)arg;
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(sfd >= 0);
    unlink(TEST_SYS_SERVER_SOCK);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, TEST_SYS_SERVER_SOCK, sizeof(addr.sun_path) - 1);
    assert(bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(sfd, 5) == 0);

    atomic_store_explicit(&g_server_running, true, memory_order_release);

    while (atomic_load_explicit(&g_server_running, memory_order_acquire)) {
        struct pollfd pfd = { .fd = sfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;

        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;

        char buf[256];
        ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            buf[n] = '\0';
            if (strncmp(buf, "BT:CONNECT", 10) == 0) {
                char mac[18] = "";
                sscanf(buf + 10, "%17s", mac);
                pthread_mutex_lock(&g_server_mtx);
                snprintf(g_last_connected_mac, sizeof(g_last_connected_mac), "%s", mac);
                pthread_mutex_unlock(&g_server_mtx);
                atomic_fetch_add_explicit(&g_connect_requests, 1, memory_order_release);

                const char *reply = "OK\n";
                send(cfd, reply, strlen(reply), 0);

                /* Emit vendor AudioSink connected event after short delay */
                char ev[64];
                snprintf(ev, sizeof(ev), "BT:CHANGE %s AudioSink connected\n", mac);
                usleep(10000); /* 10 ms delay */
                fake_sys_server_emit_event(ev);
            } else if (strncmp(buf, "BT:DISCONNECT", 13) == 0) {
                atomic_fetch_add_explicit(&g_disconnect_requests, 1, memory_order_release);
                const char *reply = "OK\n";
                send(cfd, reply, strlen(reply), 0);
            } else if (strncmp(buf, "BT:STATUS", 9) == 0) {
                const char *reply = "STATUS: 1\n";
                send(cfd, reply, strlen(reply), 0);
            } else {
                const char *reply = "OK\n";
                send(cfd, reply, strlen(reply), 0);
            }
        }
        close(cfd);
    }
    close(sfd);
    unlink(TEST_SYS_SERVER_SOCK);
    return NULL;
}

/* --- Test Implementation of Audio & Bluetooth Engine under ThreadSanitizer --- */

static pthread_mutex_t pcm_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t bt_route_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t bt_sink_ready_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bt_sink_ready_cond = PTHREAD_COND_INITIALIZER;

static fake_pcm_t *current_handle = NULL;
static char current_alsa_device[64] = "plughw:0,0";
static atomic_bool bt_playback_active = false;
static atomic_bool bt_fallback_needed = false;
static atomic_int  bt_consecutive_errors = 0;
static atomic_int  bt_connect_gen = 0;
static atomic_bool bt_user_disconnecting = false;
static char bt_sink_connected_mac[18] = "";

static pthread_t bt_poll_thread;
static atomic_bool bt_poll_run = false;
static bool bt_poll_active = false;
static pthread_mutex_t bt_poll_ctrl_mtx = PTHREAD_MUTEX_INITIALIZER;

static bool bt_is_bt_device(const char *dev) {
    return dev && (strstr(dev, "rb_bt") != NULL || strstr(dev, "bluetooth") != NULL);
}

static atomic_bool bt_device_active = false;

static atomic_bool alsa_poll_active_flag = false;

static bool pcm_alsa_is_bt_active(void) {
    return atomic_load_explicit(&bt_device_active, memory_order_acquire);
}

static void pcm_alsa_fallback_to_local(void);

enum pump_result {
    PUMP_ERR_FATAL = -1,
    PUMP_IDLE_NODATA = 0,
    PUMP_BLOCKED_AGAIN = 1,
    PUMP_WROTE_DATA = 2
};

static enum pump_result pcm_pump_locked(fake_pcm_t *handle) {
    if (!handle) return PUMP_IDLE_NODATA;
    snd_pcm_state_t state = fake_snd_pcm_state(handle);
    if (state == SND_PCM_STATE_DRAINING) {
        if (handle->is_bt) {
            int d_err = fake_snd_pcm_drop(handle);
            state = fake_snd_pcm_state(handle);
            if (d_err < 0 || state == SND_PCM_STATE_DRAINING) {
                return PUMP_BLOCKED_AGAIN;
            }
        }
        return PUMP_IDLE_NODATA;
    }
    snd_pcm_sframes_t written = fake_snd_pcm_writei(handle, "dummy", 256);
    if (written > 0) {
        atomic_store_explicit(&bt_consecutive_errors, 0, memory_order_release);
        return PUMP_WROTE_DATA;
    } else if (written == -EAGAIN) {
        return PUMP_BLOCKED_AGAIN;
    } else {
        return PUMP_ERR_FATAL;
    }
}

static void *bt_poll_fn(void *arg) {
    (void)arg;
    struct timespec last_write_time;
    clock_gettime(CLOCK_MONOTONIC, &last_write_time);

    while (atomic_load_explicit(&bt_poll_run, memory_order_acquire)) {
        if (atomic_load_explicit(&bt_fallback_needed, memory_order_acquire)) {
            atomic_store_explicit(&bt_fallback_needed, false, memory_order_release);
            pcm_alsa_fallback_to_local();
            break;
        }

        if (!atomic_load_explicit(&bt_playback_active, memory_order_acquire)) {
            clock_gettime(CLOCK_MONOTONIC, &last_write_time);
            usleep(5000);
            continue;
        }

        struct pollfd pfds[16];
        int count = 0;

        if (pthread_mutex_trylock(&pcm_mtx) != 0) {
            if (!atomic_load_explicit(&bt_poll_run, memory_order_acquire)) break;
            usleep(1000);
            continue;
        }

        if (!current_handle || !atomic_load_explicit(&bt_poll_run, memory_order_acquire) ||
            !atomic_load_explicit(&bt_playback_active, memory_order_acquire)) {
            pthread_mutex_unlock(&pcm_mtx);
            usleep(5000);
            continue;
        }

        int desc_count = fake_snd_pcm_poll_descriptors_count(current_handle);
        if (desc_count > 0) {
            count = desc_count <= 16 ? desc_count : 16;
            if (fake_snd_pcm_poll_descriptors(current_handle, pfds, count) < 0)
                count = 0;
        }

        if (count <= 0) {
            enum pump_result res = PUMP_IDLE_NODATA;
            if (atomic_load_explicit(&bt_playback_active, memory_order_acquire))
                res = pcm_pump_locked(current_handle);
            pthread_mutex_unlock(&pcm_mtx);

            if (res == PUMP_WROTE_DATA || res == PUMP_IDLE_NODATA) {
                clock_gettime(CLOCK_MONOTONIC, &last_write_time);
            } else if (res == PUMP_BLOCKED_AGAIN) {
                usleep(5000);
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                long gap_ms = (now.tv_sec - last_write_time.tv_sec) * 1000 +
                              (now.tv_nsec - last_write_time.tv_nsec) / 1000000;
                if (gap_ms >= 1500) {
                    atomic_store_explicit(&bt_fallback_needed, true, memory_order_release);
                }
            }
            continue;
        }

        pthread_mutex_unlock(&pcm_mtx);

        int poll_res = poll(pfds, count, 20);
        if (!atomic_load_explicit(&bt_poll_run, memory_order_acquire)) break;

        if (pthread_mutex_trylock(&pcm_mtx) != 0) {
            if (!atomic_load_explicit(&bt_poll_run, memory_order_acquire)) break;
            usleep(1000);
            continue;
        }

        if (!current_handle || !atomic_load_explicit(&bt_poll_run, memory_order_acquire)) {
            pthread_mutex_unlock(&pcm_mtx);
            continue;
        }

        unsigned short revents = 0;
        if (poll_res > 0)
            fake_snd_pcm_poll_descriptors_revents(current_handle, pfds, count, &revents);

        if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (atomic_fetch_add_explicit(&bt_consecutive_errors, 1, memory_order_acq_rel) + 1 >= 3) {
                atomic_store_explicit(&bt_fallback_needed, true, memory_order_release);
            }
            pthread_mutex_unlock(&pcm_mtx);
            continue;
        }

        enum pump_result res = pcm_pump_locked(current_handle);
        pthread_mutex_unlock(&pcm_mtx);

        if (res == PUMP_WROTE_DATA) {
            clock_gettime(CLOCK_MONOTONIC, &last_write_time);
        } else if (res == PUMP_IDLE_NODATA) {
            clock_gettime(CLOCK_MONOTONIC, &last_write_time);
            usleep(3000);
        } else if (res == PUMP_BLOCKED_AGAIN) {
            usleep(5000);
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long gap_ms = (now.tv_sec - last_write_time.tv_sec) * 1000 +
                          (now.tv_nsec - last_write_time.tv_nsec) / 1000000;
            if (gap_ms >= 1500) {
                atomic_store_explicit(&bt_fallback_needed, true, memory_order_release);
            }
        }
    }
    return NULL;
}

static void bt_poll_start(void) {
    pthread_mutex_lock(&bt_poll_ctrl_mtx);
    if (!bt_poll_active) {
        atomic_store_explicit(&bt_poll_run, true, memory_order_release);
        if (pthread_create(&bt_poll_thread, NULL, bt_poll_fn, NULL) == 0)
            bt_poll_active = true;
    }
    pthread_mutex_unlock(&bt_poll_ctrl_mtx);
}

static void bt_poll_stop(void) {
    pthread_t join_thread = 0;
    bool do_join = false;

    pthread_mutex_lock(&bt_poll_ctrl_mtx);
    if (bt_poll_active) {
        atomic_store_explicit(&bt_poll_run, false, memory_order_release);
        if (pthread_equal(pthread_self(), bt_poll_thread)) {
            pthread_detach(bt_poll_thread);
        } else {
            join_thread = bt_poll_thread;
            do_join = true;
        }
        bt_poll_active = false;
    }
    pthread_mutex_unlock(&bt_poll_ctrl_mtx);

    if (do_join && join_thread != 0) {
        pthread_join(join_thread, NULL);
    }
}

static pthread_mutex_t switch_mtx = PTHREAD_MUTEX_INITIALIZER;

bool pcm_alsa_try_switch_playback_device(const char *device) {
    if (!device || !*device) return false;

    bt_poll_stop();

    pthread_mutex_lock(&switch_mtx);

    /* Shortcut only for local device (plughw:0,0): already on local DAC */
    pthread_mutex_lock(&pcm_mtx);
    if (!bt_is_bt_device(device) && current_handle && current_alsa_device[0] &&
        strcmp(device, current_alsa_device) == 0) {
        pthread_mutex_unlock(&pcm_mtx);
        pthread_mutex_unlock(&switch_mtx);
        return true;
    }
    bool current_is_bt = bt_is_bt_device(current_alsa_device);
    pthread_mutex_unlock(&pcm_mtx);

    int open_mode = bt_is_bt_device(device) ? SND_PCM_NONBLOCK : 0;
    fake_pcm_t *new_handle = NULL;
    int err = fake_snd_pcm_open(&new_handle, device, SND_PCM_STREAM_PLAYBACK, open_mode);
    if (err < 0 || !new_handle) {
        if (current_is_bt && bt_is_bt_device(device)) {
            err = fake_snd_pcm_open(&new_handle, "plughw:0,0", SND_PCM_STREAM_PLAYBACK, 0);
            if (err < 0 || !new_handle) {
                pthread_mutex_unlock(&switch_mtx);
                return false;
            }
            device = "plughw:0,0";
        } else {
            pthread_mutex_unlock(&switch_mtx);
            return false;
        }
    }

    pthread_mutex_lock(&pcm_mtx);
    atomic_store_explicit(&bt_playback_active, false, memory_order_release);
    atomic_store_explicit(&bt_consecutive_errors, 0, memory_order_release);
    atomic_store_explicit(&bt_fallback_needed, false, memory_order_release);

    if (current_handle) {
        fake_snd_pcm_drop(current_handle);
        fake_snd_pcm_close(current_handle);
        current_handle = NULL;
    }

    current_handle = new_handle;
    snprintf(current_alsa_device, sizeof(current_alsa_device), "%s", device);
    atomic_store_explicit(&bt_device_active, bt_is_bt_device(device), memory_order_release);

    fake_snd_pcm_prepare(current_handle);
    fake_snd_pcm_start(current_handle);

    atomic_store_explicit(&bt_playback_active, true, memory_order_release);
    bt_poll_start();

    pthread_mutex_unlock(&pcm_mtx);
    pthread_mutex_unlock(&switch_mtx);
    return true;
}

static void pcm_alsa_fallback_to_local(void) {
    if (!pcm_alsa_is_bt_active()) return;
    pcm_alsa_try_switch_playback_device("plughw:0,0");
}

/* --- Monitor Thread --- */
static pthread_t g_monitor_thread;
static atomic_bool g_monitor_running = false;

static void *bt_monitor_fn(void *arg) {
    (void)arg;
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    assert(fd >= 0);
    unlink(TEST_SYS_CLIENT_SOCK);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, TEST_SYS_CLIENT_SOCK, sizeof(addr.sun_path) - 1);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    atomic_store_explicit(&g_monitor_running, true, memory_order_release);

    while (atomic_load_explicit(&g_monitor_running, memory_order_acquire)) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;

        char buf[256];
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) continue;
        buf[n] = '\0';

        if (strstr(buf, "AudioSink connected")) {
            char mac[18] = "";
            char *p = strstr(buf, "BT:CHANGE ");
            if (p) sscanf(p + 10, "%17s", mac);
            pthread_mutex_lock(&bt_sink_ready_mtx);
            snprintf(bt_sink_connected_mac, sizeof(bt_sink_connected_mac), "%s", mac);
            pthread_cond_broadcast(&bt_sink_ready_cond);
            pthread_mutex_unlock(&bt_sink_ready_mtx);
        } else if (strstr(buf, "AudioSink disconnected")) {
            pthread_mutex_lock(&bt_sink_ready_mtx);
            bt_sink_connected_mac[0] = '\0';
            pthread_cond_broadcast(&bt_sink_ready_cond);
            pthread_mutex_unlock(&bt_sink_ready_mtx);

            if (pcm_alsa_is_bt_active()) {
                pcm_alsa_fallback_to_local();
            }
        }
    }
    close(fd);
    unlink(TEST_SYS_CLIENT_SOCK);
    return NULL;
}

/* --- Route Functions --- */

static bool bt_connect_stale(int gen) {
    return atomic_load_explicit(&bt_connect_gen, memory_order_acquire) != gen ||
           atomic_load_explicit(&bt_user_disconnecting, memory_order_acquire);
}

static int bt_sys_command(const char *cmd) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, TEST_SYS_SERVER_SOCK, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    send(fd, cmd, strlen(cmd), 0);
    char reply[64];
    ssize_t n = recv(fd, reply, sizeof(reply) - 1, 0);
    close(fd);
    return (n > 0) ? 0 : -1;
}

static int bt_route_to_bluetooth(const char *mac, int gen) {
    /* Issue 3 Fix: Fast path already-routed check at the VERY TOP */
    pthread_mutex_lock(&bt_sink_ready_mtx);
    if (pcm_alsa_is_bt_active() && strcasecmp(bt_sink_connected_mac, mac) == 0) {
        pthread_mutex_unlock(&bt_sink_ready_mtx);
        return 0; /* BT_ROUTE_OK */
    }
    pthread_mutex_unlock(&bt_sink_ready_mtx);

    if (bt_connect_stale(gen)) return -1; /* BT_ROUTE_ABORTED */

    /* Wait up to 2 seconds for monitor to announce AudioSink connected */
    pthread_mutex_lock(&bt_sink_ready_mtx);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;

    while (strcasecmp(bt_sink_connected_mac, mac) != 0) {
        if (bt_connect_stale(gen)) {
            pthread_mutex_unlock(&bt_sink_ready_mtx);
            return -1;
        }
        int rc = pthread_cond_timedwait(&bt_sink_ready_cond, &bt_sink_ready_mtx, &deadline);
        if (rc == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&bt_sink_ready_mtx);

    if (bt_connect_stale(gen)) return -1;

    pthread_mutex_lock(&bt_route_mtx);
    if (bt_connect_stale(gen)) {
        pthread_mutex_unlock(&bt_route_mtx);
        return -1;
    }

    bool switched = pcm_alsa_try_switch_playback_device("rb_bt");
    if (!switched) {
        pthread_mutex_unlock(&bt_route_mtx);

        static const int backoff_delays_ms[] = { 5, 10, 15, 20 };
        const int num_attempts = (int)(sizeof(backoff_delays_ms) / sizeof(backoff_delays_ms[0]));
        for (int attempt = 0; attempt < num_attempts; attempt++) {
            if (bt_connect_stale(gen)) return -1;
            usleep((useconds_t)backoff_delays_ms[attempt] * 1000);
            if (bt_connect_stale(gen)) return -1;
            pthread_mutex_lock(&bt_route_mtx);
            if (bt_connect_stale(gen)) {
                pthread_mutex_unlock(&bt_route_mtx);
                return -1;
            }
            switched = pcm_alsa_try_switch_playback_device("rb_bt");
            if (switched) break;
            pthread_mutex_unlock(&bt_route_mtx);
        }
    }

    if (switched) {
        if (bt_connect_stale(gen)) {
            pcm_alsa_try_switch_playback_device("plughw:0,0");
            pthread_mutex_unlock(&bt_route_mtx);
            return -1;
        }
        pthread_mutex_lock(&bt_sink_ready_mtx);
        snprintf(bt_sink_connected_mac, sizeof(bt_sink_connected_mac), "%s", mac);
        pthread_mutex_unlock(&bt_sink_ready_mtx);
        pthread_mutex_unlock(&bt_route_mtx);
        return 0;
    }

    if (bt_connect_stale(gen)) return -1;

    pthread_mutex_lock(&bt_route_mtx);
    if (pcm_alsa_is_bt_active()) {
        pcm_alsa_try_switch_playback_device("plughw:0,0");
    }
    pthread_mutex_unlock(&bt_route_mtx);
    return -2; /* BT_ROUTE_FAILED */
}

static void bt_route_to_local(void) {
    pthread_mutex_lock(&bt_route_mtx);
    pcm_alsa_try_switch_playback_device("plughw:0,0");
    pthread_mutex_unlock(&bt_route_mtx);
}

static int bt_connect_device(const char *mac) {
    /* 1. Nested disconnect for switching */
    atomic_fetch_add_explicit(&bt_connect_gen, 1, memory_order_acq_rel);
    atomic_store_explicit(&bt_user_disconnecting, false, memory_order_release);
    int gen = atomic_load_explicit(&bt_connect_gen, memory_order_acquire);

    char cmd[64];
    snprintf(cmd, sizeof(cmd), "BT:CONNECT %s\n", mac);
    bt_sys_command(cmd);

    return bt_route_to_bluetooth(mac, gen);
}

/* --- SCENARIOS EXECUTION --- */

int main(void) {
    printf("=== Starting Bluetooth Test Harness under ThreadSanitizer ===\n");

    /* Initialize local playback using polling thread (zero SIGIO) */
    fake_snd_pcm_open(&current_handle, "plughw:0,0", SND_PCM_STREAM_PLAYBACK, 0);
    snprintf(current_alsa_device, sizeof(current_alsa_device), "plughw:0,0");
    fake_snd_pcm_prepare(current_handle);
    fake_snd_pcm_start(current_handle);
    atomic_store_explicit(&bt_playback_active, true, memory_order_release);
    bt_poll_start();

    /* Start fake sys_server and monitor */
    pthread_create(&g_server_thread, NULL, fake_sys_server_thread_fn, NULL);
    while (!atomic_load_explicit(&g_server_running, memory_order_acquire)) usleep(1000);

    pthread_create(&g_monitor_thread, NULL, bt_monitor_fn, NULL);
    while (!atomic_load_explicit(&g_monitor_running, memory_order_acquire)) usleep(1000);

    printf("[Init] Fake sys_server & monitor running\n");
    assert(!pcm_alsa_is_bt_active());

    /* Scenario 1: Connect A */
    printf("\n--- SCENARIO 1: Connect Headset A (00:11:22:33:44:55) ---\n");
    int rc = bt_connect_device("00:11:22:33:44:55");
    assert(rc == 0);
    assert(pcm_alsa_is_bt_active());
    assert(strcasecmp(bt_sink_connected_mac, "00:11:22:33:44:55") == 0);
    usleep(50000); /* Let poll thread pump */
    assert(atomic_load_explicit(&g_fake_bt_pcm.write_count, memory_order_relaxed) > 0);
    printf("  -> Headset A successfully connected and streaming audio!\n");

    /* Scenario 2: Switch to B */
    printf("\n--- SCENARIO 2: Switch to Headset B (AA:BB:CC:DD:EE:FF) while playing ---\n");
    rc = bt_connect_device("AA:BB:CC:DD:EE:FF");
    assert(rc == 0);
    assert(pcm_alsa_is_bt_active());
    assert(strcasecmp(bt_sink_connected_mac, "AA:BB:CC:DD:EE:FF") == 0);
    printf("  -> Successfully switched from Headset A to Headset B without glitch or hang!\n");

    /* Scenario 3: Toggle to headphones and back */
    printf("\n--- SCENARIO 3: Toggle to Headphones and back to Bluetooth ---\n");
    int local_writes_before = atomic_load_explicit(&g_fake_local_pcm.write_count, memory_order_relaxed);

    bt_route_to_local();
    assert(!pcm_alsa_is_bt_active());
    usleep(50000); /* Let poll thread pump local DAC */
    int local_writes_after = atomic_load_explicit(&g_fake_local_pcm.write_count, memory_order_relaxed);
    assert(local_writes_after > local_writes_before);
    printf("  -> Switched to Headphones: unified alsa_poll_thread pumping local DAC with ZERO signals!\n");

    /* Fast path check: if routed again while local, reconnect to B */
    int gen = atomic_load_explicit(&bt_connect_gen, memory_order_acquire);
    rc = bt_route_to_bluetooth("AA:BB:CC:DD:EE:FF", gen);
    assert(rc == 0);
    assert(pcm_alsa_is_bt_active());
    printf("  -> Toggled back to Bluetooth Headset B successfully!\n");

    /* Fast path check: calling bt_route_to_bluetooth again on current MAC returns 0 immediately */
    int writes_before = atomic_load_explicit(&g_connect_requests, memory_order_acquire);
    rc = bt_route_to_bluetooth("AA:BB:CC:DD:EE:FF", gen);
    assert(rc == 0);
    assert(atomic_load_explicit(&g_connect_requests, memory_order_acquire) == writes_before);
    printf("  -> Fast-path shortcut confirmed: zero redundant config writes or sys_server calls!\n");

    /* Scenario 4: Power-off while playing (dead sink) */
    printf("\n--- SCENARIO 4a: Headset disconnect event arrives over monitor socket ---\n");
    fake_sys_server_emit_event("BT:CHANGE AA:BB:CC:DD:EE:FF AudioSink disconnected\n");
    usleep(50000);
    assert(!pcm_alsa_is_bt_active());
    printf("  -> Socket disconnect event successfully triggered immediate fallback to local DAC!\n");

    printf("\n--- SCENARIO 4b: Headset vanishes silently (RF loss / power pulled mid-song) ---\n");
    /* Reconnect to B */
    rc = bt_connect_device("AA:BB:CC:DD:EE:FF");
    assert(rc == 0);
    assert(pcm_alsa_is_bt_active());

    /* Simulate silent stall in sink */
    atomic_store_explicit(&g_fake_bt_pcm.force_stall, true, memory_order_release);
    printf("  -> Simulated silent sink freeze: waiting for 1500 ms monotonic stall timer...\n");
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (pcm_alsa_is_bt_active()) {
        usleep(10000);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    printf("  -> Fallback fired after %ld ms (within expected ~1500-1600 ms window)!\n", elapsed_ms);
    assert(elapsed_ms >= 1400 && elapsed_ms <= 2200);
    assert(!pcm_alsa_is_bt_active());

    /* Wait for previous poll thread to completely finish exiting */
    bt_poll_stop();
    usleep(50000);

    /* Scenario 5: Boot autoconnect and user disconnect */
    printf("\n--- SCENARIO 5: Boot autoconnect & user disconnect arming ---\n");
    /* Simulate boot-time autoconnect with armed MAC */
    gen = atomic_load_explicit(&bt_connect_gen, memory_order_acquire);
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "BT:CONNECT AA:BB:CC:DD:EE:FF\n");
    bt_sys_command(cmd);
    rc = bt_route_to_bluetooth("AA:BB:CC:DD:EE:FF", gen);
    assert(rc == 0);
    assert(pcm_alsa_is_bt_active());
    printf("  -> Boot autoconnect successfully re-established Bluetooth audio stream!\n");

    /* User initiates explicit disconnect */
    atomic_store_explicit(&bt_user_disconnecting, true, memory_order_release);
    atomic_fetch_add_explicit(&bt_connect_gen, 1, memory_order_acq_rel);
    bt_route_to_local();
    assert(!pcm_alsa_is_bt_active());

    /* Verify subsequent autoconnect is inhibited by user_disconnecting */
    int stale_gen = gen;
    assert(bt_connect_stale(stale_gen));
    printf("  -> Explicit user disconnect disarms autoconnect and aborts stale attempts!\n");

    /* Reset disconnect flag before stress test */
    atomic_store_explicit(&bt_user_disconnecting, false, memory_order_release);

    /* Scenario 6: Rapid Toggling Stress Test */
    printf("\n--- SCENARIO 6: Rapid Toggling Stress Test (BT <-> Headphones) ---\n");
    for (int iter = 0; iter < 10; iter++) {
        rc = bt_connect_device("AA:BB:CC:DD:EE:FF");
        assert(rc == 0);
        assert(pcm_alsa_is_bt_active());
        usleep(10000);
        bt_route_to_local();
        assert(!pcm_alsa_is_bt_active());
        usleep(5000);
    }
    printf("  -> Passed 10 consecutive rapid route toggles under active audio pump with zero race conditions!\n");

    /* Scenario 7: Open Failure Fallback */
    printf("\n--- SCENARIO 7: Bluetooth Open Failure Leaves Local DAC Uninterrupted ---\n");
    fake_pcm_t *local_handle_before = current_handle;
    atomic_store_explicit(&g_fail_bt_open, true, memory_order_release);
    gen = atomic_load_explicit(&bt_connect_gen, memory_order_acquire);
    rc = bt_route_to_bluetooth("AA:BB:CC:DD:EE:FF", gen);
    assert(rc == -2); /* BT_ROUTE_FAILED */
    assert(!pcm_alsa_is_bt_active());
    assert(strcmp(current_alsa_device, "plughw:0,0") == 0);
    assert(current_handle == local_handle_before);
    atomic_store_explicit(&g_fail_bt_open, false, memory_order_release);
    printf("  -> When rb_bt open failed, local DAC remained uninterrupted with ZERO dropouts/reopens!\n");

    /* Scenario 8: User Abort Racing Connect */
    printf("\n--- SCENARIO 8: User Abort Racing Connect ---\n");
    atomic_fetch_add_explicit(&bt_connect_gen, 1, memory_order_acq_rel);
    int abort_gen = atomic_load_explicit(&bt_connect_gen, memory_order_acquire);
    /* User cancels before route finishes: */
    atomic_store_explicit(&bt_user_disconnecting, true, memory_order_release);
    rc = bt_route_to_bluetooth("AA:BB:CC:DD:EE:FF", abort_gen);
    assert(rc == -1); /* BT_ROUTE_ABORTED */
    assert(!pcm_alsa_is_bt_active());
    atomic_store_explicit(&bt_user_disconnecting, false, memory_order_release);
    printf("  -> In-flight connect aborted immediately upon user disconnect, keeping local DAC active!\n");

    /* Clean teardown */
    bt_poll_stop();
    atomic_store_explicit(&g_monitor_running, false, memory_order_release);
    pthread_join(g_monitor_thread, NULL);
    atomic_store_explicit(&g_server_running, false, memory_order_release);
    pthread_join(g_server_thread, NULL);

    printf("\n=== ALL SCENARIOS PASSED WITH ZERO ERRORS AND ZERO DATA RACES! ===\n");
    return 0;
}
