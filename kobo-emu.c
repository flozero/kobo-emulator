// kobo-emu : une fenêtre qui se comporte comme l'écran et le tactile d'une Kobo Libra Colour.
//
// Ton app tourne sur le PC, mais trouve les mêmes fichiers que sur la Kobo :
//   /dev/fb0           l'écran : pixels en mémoire (mmap) + ioctl HWTCON pour rafraîchir l'encre
//   /dev/input/event1  le tactile : événements Linux (evdev), axes comme la vraie dalle
//   /dev/input/event0  les boutons de page : les touches ↓ → Page suivante et ↑ ← Page précédente ; Fin : marche
//   tout autre chemin  pris dans une copie de rootfs/ s'il y existe (batterie, éclairage, wifi…)
//
// Comment : l'app est lancée sous un filtre seccomp. Chaque open/openat/ioctl de l'app
// passe d'abord par kobo-emu, qui répond à la place du noyau pour les fichiers Kobo,
// et laisse passer tout le reste. Ça marche quel que soit le langage (C, Go, Rust, Lua…).
//
// Chaque émulateur a son dossier, $XDG_RUNTIME_DIR/kobo-emu.PID/ : la copie de rootfs/, et tmp/, où vont les
// /tmp/kobo-os-* de l'app. Deux émulateurs ne partagent donc rien ; le dossier est effacé à la fin.
//
// Usage : kobo-emu [--watch DOSSIER] [--scale 0.75] [--ideal] [-v] -- commande args...
//   --watch : relance l'app à chaque sauvegarde dans DOSSIER ou ses sous-dossiers (la fenêtre reste ouverte)
//   --ideal : écran parfait (pas de lenteur, pas de ghosting, couleurs pures)
//   -v      : affiche chaque appel intercepté

#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <ftw.h>
#include <limits.h>
#include <linux/audit.h>
#include <linux/fb.h>
#include <linux/filter.h>
#include <linux/input.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// La Libra Colour (valeurs tirées de KOReader, à vérifier sur la vraie liseuse)
// ---------------------------------------------------------------------------

#define W 1264
#define H 1680
#define STRIDE W                  // pixels par ligne
#define FB_SIZE (STRIDE * H * 4)  // 32 bits par pixel
#define PRODUCT "monza"           // nom de code de la Libra Colour
#define PEN_PRESSURE_MAX 4095     // la pression du stylet (MPP) : 0..4095, comme la vraie dalle
#define PEN_HOVER 15              // ABS_MT_DISTANCE d'un stylet en survol (0 : posé)

// Driver d'encre MediaTek (HWTCON), comme dans ffi/mxcfb_kobo_h.lua de KOReader.
struct hwtcon_update_data {
    uint32_t top, left, width, height;
    uint32_t waveform_mode, update_mode, update_marker;
    uint32_t flags;
    int32_t dither_mode;
};
struct hwtcon_update_marker_data {
    uint32_t update_marker, collision_test;
};
#define HWTCON_SET_TEMPERATURE            0x4004462cUL
#define HWTCON_SEND_UPDATE                0x4024462eUL
#define HWTCON_WAIT_FOR_UPDATE_COMPLETE   0xc008462fUL
#define HWTCON_GET_WORK_BUFFER            0xc0044634UL
#define HWTCON_WAIT_FOR_UPDATE_SUBMISSION 0x40044637UL
#define HWTCON_GET_TEMPERATURE            0x80044638UL
#define HWTCON_FLAG_FORCE_A2_OUTPUT       16
#define HWTCON_FLAG_CFA_SKIP              0x8000 // pas de traitement couleur par le driver
#define UPDATE_MODE_FULL                  1
#define TEMPERATURE 29 // °C : celle des mesures de kobo-os

enum waveform {
    WF_INIT = 0,    // efface en blanc
    WF_DU = 1,      // rapide, noir et blanc
    WF_GC16 = 2,    // 16 gris, propre
    WF_GL16 = 3,
    WF_GLR16 = 4,
    WF_A2 = 6,      // très rapide, noir et blanc
    WF_GCK16 = 8,   // mode nuit
    WF_GLKW16 = 9,  // mode nuit
    WF_GCC16 = 10,  // couleur
    WF_GLRC16 = 11, // couleur
    WF_AUTO = 257,
};

// ---------------------------------------------------------------------------
// État partagé
// ---------------------------------------------------------------------------

static int verbose;
static char rootfs[PATH_MAX]; // la copie de rootfs/ propre à cet émulateur
static char self[PATH_MAX];   // notre exécutable

static int fb_fd;          // la mémoire de /dev/fb0 (memfd)
static uint32_t *fb;       // la même mémoire, vue par l'émulateur
static uint32_t panel[W * H]; // ce que l'encre affiche vraiment
// L'état de chaque pixel pour le driver (0 à 31 : le gris, 4 bits, fois deux), et celui d'avant (q_lock).
static uint8_t state_now[W * H], state_before[W * H];

static int touch_r, touch_w;     // tube du tactile : l'app lit, l'émulateur écrit
static int buttons_r, buttons_w; // tube des boutons

// Les boutons de page de la Libra Colour : KEY_F23 et KEY_F24, comme dans KOReader
// (lequel avance, lequel recule : à vérifier sur la liseuse).
#define BUTTON_BACK KEY_F23
#define BUTTON_FORWARD KEY_F24
static ino_t touch_ino, buttons_ino;
static clockid_t touch_clock = CLOCK_REALTIME, buttons_clock = CLOCK_REALTIME; // EVIOCSCLOCKID, par appareil

// File des rafraîchissements demandés par l'app (thread superviseur -> fenêtre).
#define QMAX 512
// Une demande : la zone et le mode, plus une copie des pixels prise au moment de la demande
// (comme le driver de la Kobo : après l'ioctl, l'app peut déjà redessiner la zone).
struct request {
    struct hwtcon_update_data u;
    SDL_Rect area;    // zone copiée : la zone demandée, arrondie aux carrés de 2x2 de la couleur
    uint32_t *pixels; // la copie (NULL si la zone est hors de l'écran)
};
static struct request queue[QMAX];
static int q_head, q_tail;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_done = PTHREAD_COND_INITIALIZER;
static Uint32 wake_event;
static int marker_pending(uint32_t marker);
static int app_stopping; // l'app est en train d'être arrêtée : plus personne n'attend l'encre (q_lock)
static int app_drew;     // l'app a demandé au moins un affichage (q_lock)

#define LOG(...) fprintf(stderr, "[emu] " __VA_ARGS__)
#define VLOG(...) do { if (verbose) LOG(__VA_ARGS__); } while (0)

// ---------------------------------------------------------------------------
// Lire et écrire dans la mémoire de l'app
// ---------------------------------------------------------------------------

static int mem_read(pid_t pid, uint64_t addr, void *buf, size_t len) {
    struct iovec local = {buf, len}, remote = {(void *)addr, len};
    return process_vm_readv(pid, &local, 1, &remote, 1, 0) == (ssize_t)len ? 0 : -1;
}

static int mem_write(pid_t pid, uint64_t addr, const void *buf, size_t len) {
    struct iovec local = {(void *)buf, len}, remote = {(void *)addr, len};
    return process_vm_writev(pid, &local, 1, &remote, 1, 0) == (ssize_t)len ? 0 : -1;
}

// Lit une chaîne C page par page (elle peut finir juste avant une page non mappée).
static int mem_read_string(pid_t pid, uint64_t addr, char *out, size_t max) {
    size_t got = 0;
    while (got < max - 1) {
        size_t chunk = 4096 - ((addr + got) % 4096);
        if (chunk > max - 1 - got) chunk = max - 1 - got;
        if (mem_read(pid, addr + got, out + got, chunk) < 0) return -1;
        if (memchr(out + got, 0, chunk)) return 0;
        got += chunk;
    }
    out[max - 1] = 0;
    return 0;
}

// ---------------------------------------------------------------------------
// Répondre au noyau à la place de l'appel système
// ---------------------------------------------------------------------------

static void reply(int lfd, uint64_t id, int64_t val, int err) {
    struct seccomp_notif_resp resp = {.id = id, .val = val, .error = err};
    ioctl(lfd, SECCOMP_IOCTL_NOTIF_SEND, &resp);
}

static void reply_continue(int lfd, uint64_t id) {
    struct seccomp_notif_resp resp = {.id = id, .flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE};
    ioctl(lfd, SECCOMP_IOCTL_NOTIF_SEND, &resp);
}

// Après une écriture dans la mémoire de l'app : EFAULT si elle a échoué, comme le noyau.
static void reply_written(int lfd, uint64_t id, int failed, int64_t val) {
    if (failed) reply(lfd, id, 0, -EFAULT);
    else reply(lfd, id, val, 0);
}

// Rouvre un de nos fichiers avec les options de l'app (lecture seule, non bloquant…),
// pour qu'elle ait sa propre ouverture, comme avec un vrai périphérique.
static int reopen(int fd, int open_flags) {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    return open(path, (open_flags & (O_ACCMODE | O_NONBLOCK)) | O_CLOEXEC);
}

// Donne à l'app un de nos fichiers, comme si son open() l'avait ouvert.
static void reply_with_fd(int lfd, uint64_t id, int srcfd, int open_flags) {
    struct seccomp_notif_addfd addfd = {
        .id = id,
        .flags = SECCOMP_ADDFD_FLAG_SEND,
        .srcfd = srcfd,
        .newfd_flags = open_flags & O_CLOEXEC,
    };
    if (ioctl(lfd, SECCOMP_IOCTL_NOTIF_ADDFD, &addfd) < 0) reply(lfd, id, 0, -errno);
}

// ---------------------------------------------------------------------------
// open / openat
// ---------------------------------------------------------------------------

static int is_kobo_path(const char *p) {
    return !strncmp(p, "/dev/fb", 7) || !strncmp(p, "/dev/input/", 11) ||
           !strncmp(p, "/sys/class/", 11) || !strncmp(p, "/proc/hwtcon", 12) ||
           !strncmp(p, "/mnt/onboard", 12);
}

// Le wifi est coupé : par le pilotage (wifi off), ou par l'app, qui pose ces drapeaux (sur la liseuse, wifi.sh
// éteint alors la puce). rootfs/bin/wpa_cli regarde les mêmes fichiers.
static int wifi_down(void) {
    static const char *const flags[] = {"wifi-off", "tmp/kobo-os-wifi-off", "tmp/kobo-os-wifi-pause"};
    for (int i = 0; i < 3; i++) {
        char path[PATH_MAX + 32];
        snprintf(path, sizeof path, "%s/%s", rootfs, flags[i]);
        if (access(path, F_OK) == 0) return 1;
    }
    return 0;
}

static int ends_with(const char *s, const char *end) {
    size_t n = strlen(s), m = strlen(end);
    return n >= m && !strcmp(s + n - m, end);
}

// Les chemins qui ne sont pas ceux de rootfs/ : 1 et le vrai chemin dans real, 0 sinon.
static int redirect(const char *path, char *real, size_t size) {
    if (!strncmp(path, "/tmp/kobo-os-", 13)) { // les drapeaux et journaux de kobo-os : à chaque émulateur les siens
        snprintf(real, size, "%s%s", rootfs, path);
        return 1;
    }
    // Le Bluetooth de kobo-os : un script à côté de bin/, qui n'est que sur la liseuse. S'il manque : le nôtre.
    if (ends_with(path, "/bt.sh") && access(path, F_OK) != 0) {
        snprintf(real, size, "%s/bin/bt.sh", rootfs);
        return 1;
    }
    if (!strcmp(path, "/proc/net/wireless") && wifi_down()) { // l'interface n'y est plus
        snprintf(real, size, "/dev/null");
        return 1;
    }
    return 0;
}

static void handle_open(int lfd, struct seccomp_notif *req) {
    int is_openat = req->data.nr == __NR_openat;
    uint64_t path_addr = req->data.args[is_openat ? 1 : 0];
    int flags = (int)req->data.args[is_openat ? 2 : 1];
    mode_t mode = (mode_t)req->data.args[is_openat ? 3 : 2];

    char path[PATH_MAX];
    if (mem_read_string(req->pid, path_addr, path, sizeof path) < 0 || path[0] != '/' ||
        ioctl(lfd, SECCOMP_IOCTL_NOTIF_ID_VALID, &req->id) < 0) {
        reply_continue(lfd, req->id);
        return;
    }

    // Écrire dans un périphérique d'entrée y injecte des événements, comme sous Linux
    // (tools/kobo-ctl s'en sert pour toucher et appuyer) : on donne alors l'autre bout du tube.
    int writing = (flags & O_ACCMODE) != O_RDONLY;
    int ours = !strcmp(path, "/dev/fb0") ? fb_fd
             : !strcmp(path, "/dev/input/event1") ? (writing ? touch_w : touch_r)
             : !strcmp(path, "/dev/input/event0") ? (writing ? buttons_w : buttons_r)
             : -1;
    if (ours >= 0 && ours != fb_fd && writing) flags = (flags & ~O_ACCMODE) | O_WRONLY;
    if (ours >= 0) {
        int fd = reopen(ours, flags);
        if (fd < 0) {
            reply(lfd, req->id, 0, -errno);
            return;
        }
        VLOG("open %s\n", path);
        reply_with_fd(lfd, req->id, fd, flags);
        close(fd);
        return;
    }

    // Les autres fichiers de la Kobo viennent de notre copie de rootfs/.
    char real[PATH_MAX * 2];
    int exists = redirect(path, real, sizeof real);
    if (!exists) {
        snprintf(real, sizeof real, "%s%s", rootfs, path);
        exists = access(real, F_OK) == 0;
    }
    // Créer un fichier : seulement dans le stockage de la liseuse.
    if (!exists && (flags & O_CREAT) && !strncmp(path, "/mnt/onboard/", 13)) {
        char dir[sizeof real];
        snprintf(dir, sizeof dir, "%s", real);
        exists = access(dirname(dir), F_OK) == 0;
    }
    if (exists) {
        int fd = open(real, flags | O_CLOEXEC, mode);
        if (fd < 0) {
            reply(lfd, req->id, 0, -errno);
            return;
        }
        VLOG("open %s -> rootfs\n", path);
        reply_with_fd(lfd, req->id, fd, flags);
        close(fd);
        return;
    }

    if (is_kobo_path(path)) LOG("not emulated: open %s (add it to rootfs/ if needed)\n", path);
    reply_continue(lfd, req->id);
}

// access et unlink (et leurs variantes) : seulement pour les chemins de redirect. Les fichiers de rootfs/, eux,
// ne se voient qu'en les ouvrant : kobo-os reconnaît le PC à /sys et /mnt/onboard absents.
static void handle_path(int lfd, struct seccomp_notif *req) {
    int nr = req->data.nr, first = nr == __NR_access || nr == __NR_unlink ? 0 : 1; // sinon, un dossier d'abord
    char path[PATH_MAX], real[PATH_MAX * 2];
    if (mem_read_string(req->pid, req->data.args[first], path, sizeof path) < 0 ||
        ioctl(lfd, SECCOMP_IOCTL_NOTIF_ID_VALID, &req->id) < 0 || !redirect(path, real, sizeof real)) {
        reply_continue(lfd, req->id);
        return;
    }
    int done = nr == __NR_unlink || nr == __NR_unlinkat ? unlink(real) : access(real, (int)req->data.args[first + 1]);
    reply(lfd, req->id, 0, done < 0 ? -errno : 0);
}

// Sans wifi, plus aucun serveur, ni ceux du PC (ils jouent ceux du réseau), ni le DNS.
static void handle_connect(int lfd, struct seccomp_notif *req) {
    struct sockaddr_un a = {0};
    size_t size = req->data.args[2] < sizeof a ? req->data.args[2] : sizeof a;
    if (wifi_down() && mem_read(req->pid, req->data.args[1], &a, size) == 0) {
        int dns = a.sun_family == AF_UNIX && !strncmp(a.sun_path, "/run/systemd/resolve/", 21);
        if (a.sun_family == AF_INET || a.sun_family == AF_INET6 || dns) {
            VLOG("connect refused: no Wi-Fi\n");
            reply(lfd, req->id, 0, -ENETUNREACH);
            return;
        }
    }
    reply_continue(lfd, req->id);
}

// ---------------------------------------------------------------------------
// ioctl sur l'écran
// ---------------------------------------------------------------------------

static void fill_var(struct fb_var_screeninfo *v) {
    memset(v, 0, sizeof *v);
    v->xres = v->xres_virtual = W;
    v->yres = v->yres_virtual = H;
    v->bits_per_pixel = 32;
    v->red = (struct fb_bitfield){0, 8, 0}; // comme la Kobo : 0xAABBGGRR
    v->green = (struct fb_bitfield){8, 8, 0};
    v->blue = (struct fb_bitfield){16, 8, 0};
    v->transp = (struct fb_bitfield){24, 8, 0};
    v->rotate = 1; // valeur lue sur la Kobo
    v->width = W * 254 / 3000;  // en mm, à 300 ppi
    v->height = H * 254 / 3000;
}

static void fill_fix(struct fb_fix_screeninfo *f) {
    memset(f, 0, sizeof *f);
    snprintf(f->id, sizeof f->id, "hwtcon");
    f->smem_len = FB_SIZE;
    f->type = FB_TYPE_PACKED_PIXELS;
    f->visual = FB_VISUAL_TRUECOLOR;
    f->line_length = STRIDE * 4;
}

// Copie la zone demandée depuis /dev/fb0, au moment même de la demande.
static struct request snapshot(const struct hwtcon_update_data *u) {
    struct request rq = {.u = *u};
    if (u->left >= W || u->top >= H || u->width == 0 || u->height == 0) return rq;
    uint32_t right = u->width > W - u->left ? W : u->left + u->width;
    uint32_t bottom = u->height > H - u->top ? H : u->top + u->height;
    int x0 = u->left & ~1u, y0 = u->top & ~1u;
    int x1 = (right + 1) & ~1u, y1 = (bottom + 1) & ~1u;
    if (x1 > W) x1 = W;
    if (y1 > H) y1 = H;
    rq.area = (SDL_Rect){x0, y0, x1 - x0, y1 - y0};
    rq.pixels = malloc((size_t)rq.area.w * rq.area.h * 4);
    if (!rq.pixels) return rq;
    for (int y = 0; y < rq.area.h; y++)
        memcpy(&rq.pixels[y * rq.area.w], &fb[(y0 + y) * STRIDE + x0], (size_t)rq.area.w * 4);
    return rq;
}

// Une app attend la fin d'un affichage (3 s au plus) : dans son propre fil, pour que ses autres appels
// (le son, un téléchargement) ne soient pas bloqués pendant ce temps.
struct marker_wait {
    int lfd;
    uint64_t id, arg;
    pid_t pid;
    struct hwtcon_update_marker_data m;
};

static void *wait_marker(void *data) {
    struct marker_wait *w = data;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 3;
    pthread_mutex_lock(&q_lock);
    while (!app_stopping && marker_pending(w->m.update_marker))
        if (pthread_cond_timedwait(&q_done, &q_lock, &until) == ETIMEDOUT) break;
    pthread_mutex_unlock(&q_lock);
    w->m.collision_test = 0;
    mem_write(w->pid, w->arg, &w->m, sizeof w->m);
    reply(w->lfd, w->id, 0, 0);
    close(w->lfd);
    free(w);
    return NULL;
}

// Le tampon de travail du driver : 16 bits par pixel, l'écran couché (une ligne par x, de bas en haut).
// Bits 11 à 15 : l'état voulu par la dernière demande ; 6 à 10 : celui d'avant (kobo-os, lib/screen.c).
static int write_work_buffer(pid_t pid, uint64_t addr) {
    size_t size = (size_t)W * H * sizeof(uint16_t);
    uint16_t *work = malloc(size);
    if (!work) return -1;
    pthread_mutex_lock(&q_lock);
    for (int x = 0; x < W; x++)
        for (int y = 0; y < H; y++) {
            int p = y * W + x;
            work[x * H + (H - 1 - y)] = state_now[p] << 11 | state_before[p] << 6;
        }
    pthread_mutex_unlock(&q_lock);
    int failed = mem_write(pid, addr, work, size);
    free(work);
    return failed;
}

static void handle_fb_ioctl(int lfd, struct seccomp_notif *req, unsigned long cmd, uint64_t arg) {
    pid_t pid = req->pid;

    if (cmd == FBIOGET_VSCREENINFO) {
        struct fb_var_screeninfo v;
        fill_var(&v);
        reply_written(lfd, req->id, mem_write(pid, arg, &v, sizeof v), 0);
    } else if (cmd == FBIOPUT_VSCREENINFO) {
        // La Libra Colour reste en 32 bits, portrait : on renvoie ce qui est réellement en place.
        struct fb_var_screeninfo want, v;
        fill_var(&v);
        if (!mem_read(pid, arg, &want, sizeof want) &&
            (want.bits_per_pixel != 32 || want.rotate != 0))
            LOG("not emulated: change of depth (%u bits) or rotation (%u), ignored\n",
                want.bits_per_pixel, want.rotate);
        mem_write(pid, arg, &v, sizeof v);
        reply(lfd, req->id, 0, 0);
    } else if (cmd == FBIOGET_FSCREENINFO) {
        struct fb_fix_screeninfo f;
        fill_fix(&f);
        reply_written(lfd, req->id, mem_write(pid, arg, &f, sizeof f), 0);
    } else if (cmd == HWTCON_SEND_UPDATE) {
        struct hwtcon_update_data u;
        if (mem_read(pid, arg, &u, sizeof u)) {
            reply(lfd, req->id, 0, -EFAULT);
            return;
        }
        VLOG("refresh %ux%u+%u+%u mode=%u full=%u cfa=%u\n", u.width, u.height, u.left, u.top,
             u.waveform_mode, u.update_mode, (u.flags >> 8) & 0x7f);
        struct request rq = snapshot(&u);
        pthread_mutex_lock(&q_lock);
        app_drew = 1;
        if ((q_tail + 1) % QMAX != q_head) {
            queue[q_tail] = rq;
            q_tail = (q_tail + 1) % QMAX;
        } else {
            free(rq.pixels);
        }
        pthread_mutex_unlock(&q_lock);
        SDL_Event e = {.type = wake_event};
        SDL_PushEvent(&e);
        reply(lfd, req->id, 0, 0);
    } else if (cmd == HWTCON_WAIT_FOR_UPDATE_COMPLETE) {
        // Attend que la demande portant ce numéro soit affichée.
        struct marker_wait *w = malloc(sizeof *w);
        if (!w || mem_read(pid, arg, &w->m, sizeof w->m)) {
            free(w);
            reply(lfd, req->id, 0, -EFAULT);
            return;
        }
        w->lfd = fcntl(lfd, F_DUPFD_CLOEXEC, 0), w->id = req->id, w->arg = arg, w->pid = pid;
        pthread_t thread;
        if (pthread_create(&thread, NULL, wait_marker, w) == 0) pthread_detach(thread);
        else wait_marker(w);
    } else if (cmd == HWTCON_GET_WORK_BUFFER) {
        reply_written(lfd, req->id, write_work_buffer(pid, arg), 0);
    } else if (cmd == HWTCON_GET_TEMPERATURE) {
        int32_t celsius = TEMPERATURE;
        reply_written(lfd, req->id, mem_write(pid, arg, &celsius, sizeof celsius), 0);
    } else if (cmd == HWTCON_WAIT_FOR_UPDATE_SUBMISSION || cmd == HWTCON_SET_TEMPERATURE) {
        reply(lfd, req->id, 0, 0);
    } else {
        LOG("not emulated: ioctl 0x%lx on /dev/fb0\n", cmd);
        reply(lfd, req->id, 0, -ENOTTY);
    }
}

// ---------------------------------------------------------------------------
// ioctl sur le tactile et les boutons (evdev)
// ---------------------------------------------------------------------------

static void set_bit(uint8_t *bits, int n) { bits[n / 8] |= 1 << (n % 8); }

static void handle_input_ioctl(int lfd, struct seccomp_notif *req, unsigned long cmd, uint64_t arg,
                               int is_touch) {
    pid_t pid = req->pid;
    unsigned nr = _IOC_NR(cmd), size = _IOC_SIZE(cmd);
    uint8_t buf[256] = {0};
    if (size > sizeof buf) size = sizeof buf;

    if (_IOC_TYPE(cmd) != 'E') {
        LOG("not emulated: ioctl 0x%lx on /dev/input/event%d\n", cmd, is_touch);
        reply(lfd, req->id, 0, -ENOTTY);
        return;
    }

    if (nr == _IOC_NR(EVIOCGVERSION)) {
        int version = EV_VERSION;
        reply_written(lfd, req->id, mem_write(pid, arg, &version, sizeof version), 0);
    } else if (nr == _IOC_NR(EVIOCGID)) {
        struct input_id id = {.bustype = BUS_I2C};
        reply_written(lfd, req->id, mem_write(pid, arg, &id, sizeof id), 0);
    } else if (nr == _IOC_NR(EVIOCGRAB)) {
        reply(lfd, req->id, 0, 0);
    } else if (nr == _IOC_NR(EVIOCSCLOCKID)) {
        int clk;
        if (!mem_read(pid, arg, &clk, sizeof clk)) *(is_touch ? &touch_clock : &buttons_clock) = clk;
        reply(lfd, req->id, 0, 0);
    } else if (nr == _IOC_NR(EVIOCGNAME(0))) {
        const char *name = is_touch ? "kobo-emu touchscreen" : "kobo-emu buttons";
        size_t n = strlen(name) + 1 < size ? strlen(name) + 1 : size;
        reply_written(lfd, req->id, mem_write(pid, arg, name, n), (int64_t)n);
    } else if (nr == _IOC_NR(EVIOCGPHYS(0)) || nr == _IOC_NR(EVIOCGUNIQ(0))) {
        reply(lfd, req->id, 0, -ENOENT);
    } else if (nr == _IOC_NR(EVIOCGPROP(0))) {
        if (is_touch) set_bit(buf, INPUT_PROP_DIRECT);
        reply_written(lfd, req->id, mem_write(pid, arg, buf, size), size);
    } else if (nr == _IOC_NR(EVIOCGKEY(0)) || nr == _IOC_NR(EVIOCGLED(0)) ||
               nr == _IOC_NR(EVIOCGSND(0)) || nr == _IOC_NR(EVIOCGSW(0))) {
        reply_written(lfd, req->id, mem_write(pid, arg, buf, size), size);
    } else if (nr >= _IOC_NR(EVIOCGBIT(0, 0)) && nr < _IOC_NR(EVIOCGBIT(EV_MAX, 0))) {
        // Quels types et codes d'événements ce périphérique envoie.
        int ev = nr - _IOC_NR(EVIOCGBIT(0, 0));
        if (ev == 0) {
            set_bit(buf, EV_SYN);
            set_bit(buf, EV_KEY);
            if (is_touch) set_bit(buf, EV_ABS);
        } else if (ev == EV_KEY) {
            if (is_touch) {
                set_bit(buf, BTN_TOUCH);
                set_bit(buf, BTN_STYLUS); // les boutons du stylet
                set_bit(buf, BTN_STYLUS2);
            }
            else {
                set_bit(buf, KEY_POWER);
                set_bit(buf, BUTTON_BACK);
                set_bit(buf, BUTTON_FORWARD);
            }
        } else if (ev == EV_ABS && is_touch) {
            set_bit(buf, ABS_MT_SLOT);
            set_bit(buf, ABS_MT_POSITION_X);
            set_bit(buf, ABS_MT_POSITION_Y);
            set_bit(buf, ABS_MT_TRACKING_ID);
            set_bit(buf, ABS_MT_PRESSURE);
            set_bit(buf, ABS_MT_TOOL_TYPE); // le stylet : MT_TOOL_PEN, comme la vraie dalle
            set_bit(buf, ABS_MT_DISTANCE);
        }
        reply_written(lfd, req->id, mem_write(pid, arg, buf, size), size);
    } else if (nr >= _IOC_NR(EVIOCGABS(0)) && nr < _IOC_NR(EVIOCGABS(ABS_MAX + 1)) &&
               _IOC_DIR(cmd) == _IOC_READ) {
        // Les bornes de chaque axe. La dalle envoie X et Y échangés : X va de 0 à H-1.
        int abs = nr - _IOC_NR(EVIOCGABS(0));
        struct input_absinfo info = {0};
        if (abs == ABS_MT_POSITION_X) info.maximum = H - 1;
        else if (abs == ABS_MT_POSITION_Y) info.maximum = W - 1;
        else if (abs == ABS_MT_PRESSURE) info.maximum = PEN_PRESSURE_MAX;
        else if (abs == ABS_MT_TOOL_TYPE) info.maximum = MT_TOOL_MAX;
        else if (abs == ABS_MT_DISTANCE) info.maximum = PEN_HOVER;
        else if (abs == ABS_MT_TRACKING_ID) info.maximum = 65535;
        else if (abs == ABS_MT_SLOT) info.maximum = 9;
        reply_written(lfd, req->id, mem_write(pid, arg, &info, sizeof info), 0);
    } else {
        LOG("not emulated: ioctl 0x%lx on /dev/input/event%d\n", cmd, is_touch);
        reply(lfd, req->id, 0, -ENOTTY);
    }
}

// ---------------------------------------------------------------------------
// Le superviseur : reçoit les appels interceptés de l'app
// ---------------------------------------------------------------------------

// Quel fichier se cache derrière ce numéro de fd dans l'app ? 0 = pas à nous.
enum { NOT_OURS, IS_FB, IS_TOUCH, IS_BUTTONS };

static int which_fd(pid_t pid, int fd) {
    char link[64], target[PATH_MAX];
    snprintf(link, sizeof link, "/proc/%d/fd/%d", pid, fd);
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n < 0) return NOT_OURS;
    target[n] = 0;
    if (!strncmp(target, "/memfd:kobo-fb0", 15)) return IS_FB;
    char pipe_touch[64], pipe_buttons[64];
    snprintf(pipe_touch, sizeof pipe_touch, "pipe:[%lu]", (unsigned long)touch_ino);
    snprintf(pipe_buttons, sizeof pipe_buttons, "pipe:[%lu]", (unsigned long)buttons_ino);
    if (!strcmp(target, pipe_touch)) return IS_TOUCH;
    if (!strcmp(target, pipe_buttons)) return IS_BUTTONS;
    return NOT_OURS;
}

static void *supervise(void *arg) {
    int lfd = (int)(intptr_t)arg;
    for (;;) {
        struct pollfd p = {lfd, POLLIN, 0};
        if (poll(&p, 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!(p.revents & POLLIN)) break; // l'app est terminée

        struct seccomp_notif req;
        memset(&req, 0, sizeof req);
        if (ioctl(lfd, SECCOMP_IOCTL_NOTIF_RECV, &req) < 0) {
            if (errno == EINTR || errno == ENOENT) continue;
            break;
        }

        if (req.data.nr == __NR_open || req.data.nr == __NR_openat) {
            handle_open(lfd, &req);
        } else if (req.data.nr == __NR_connect) {
            handle_connect(lfd, &req);
        } else if (req.data.nr != __NR_ioctl) {
            handle_path(lfd, &req);
        } else {
            int fd = (int)req.data.args[0];
            unsigned long cmd = (unsigned int)req.data.args[1];
            uint64_t arg = req.data.args[2];
            switch (which_fd(req.pid, fd)) {
            case IS_FB: handle_fb_ioctl(lfd, &req, cmd, arg); break;
            case IS_TOUCH: handle_input_ioctl(lfd, &req, cmd, arg, 1); break;
            case IS_BUTTONS: handle_input_ioctl(lfd, &req, cmd, arg, 0); break;
            default: reply_continue(lfd, req.id);
            }
        }
    }
    close(lfd);
    return NULL;
}

// ---------------------------------------------------------------------------
// Lancer l'app sous le filtre seccomp
// ---------------------------------------------------------------------------

static pid_t app_pid;
static char app_end[64] = "not started"; // comment l'app s'est arrêtée
static Uint64 last_activity; // la dernière fois que l'écran, un geste ou l'app a bougé (SDL_GetTicks)

static void send_fd(int sock, int fd) {
    char data = 0, ctrl[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = {&data, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctrl, .msg_controllen = sizeof ctrl};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    sendmsg(sock, &msg, 0);
}

static int recv_fd(int sock) {
    char data, ctrl[CMSG_SPACE(sizeof(int))];
    struct iovec iov = {&data, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctrl, .msg_controllen = sizeof ctrl};
    if (recvmsg(sock, &msg, 0) <= 0) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!c) return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}

static char **app_argv;

static void start_app(void) {
    // Repart propre : tube du tactile vidé, horloge par défaut.
    char junk[4096];
    struct pollfd pending = {touch_r, POLLIN, 0};
    while (poll(&pending, 1, 0) > 0 && read(touch_r, junk, sizeof junk) > 0) {}
    touch_clock = buttons_clock = CLOCK_REALTIME;
    pthread_mutex_lock(&q_lock);
    app_stopping = app_drew = 0;
    pthread_mutex_unlock(&q_lock);
    last_activity = SDL_GetTicks();
    char pause_flag[PATH_MAX + 32]; // une app arrêtée en pleine pause du wifi ne l'a pas rallumé
    snprintf(pause_flag, sizeof pause_flag, "%s/tmp/kobo-os-wifi-pause", rootfs);
    unlink(pause_flag);

    int sp[2];
    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp);
    pid_t pid = fork();
    if (pid == 0) {
        // Dans l'enfant : poser le filtre, envoyer son "écouteur" au parent, puis devenir l'app.
        static const int watched[] = {__NR_open, __NR_openat, __NR_ioctl, __NR_connect, __NR_access,
                                      __NR_faccessat, __NR_faccessat2, __NR_unlink, __NR_unlinkat};
        struct sock_filter filter[5 + 2 * sizeof watched / sizeof watched[0]] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        };
        int n = 4;
        for (size_t i = 0; i < sizeof watched / sizeof watched[0]; i++) {
            filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, watched[i], 0, 1);
            filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF);
        }
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
        struct sock_fprog prog = {n, filter};
        close(sp[0]);
        setpgid(0, 0); // son propre groupe : l'arrêter arrête aussi les apps qu'elle a lancées
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        int lfd = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_NEW_LISTENER, &prog);
        if (lfd < 0) _exit(126);
        send_fd(sp[1], lfd);
        close(lfd);
        execvp(app_argv[0], app_argv);
        _exit(127);
    }
    close(sp[1]);
    int lfd = recv_fd(sp[0]);
    close(sp[0]);
    if (lfd < 0) {
        LOG("cannot install the seccomp filter\n");
        waitpid(pid, NULL, 0);
        return;
    }
    app_pid = pid;
    // Le fil finit de lui-même, avec le dernier programme lancé par l'app (un téléchargement en fond peut lui survivre).
    pthread_t thread;
    if (pthread_create(&thread, NULL, supervise, (void *)(intptr_t)lfd) == 0) pthread_detach(thread);
    LOG("app started (pid %d)\n", pid);
}

// Les programmes finis : l'app, et ceux qu'elle a laissés (nous sommes leur parent : PR_SET_CHILD_SUBREAPER).
static void reap(void) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid != app_pid) continue;
        if (WIFSIGNALED(status)) snprintf(app_end, sizeof app_end, "killed (signal %d)", WTERMSIG(status));
        else snprintf(app_end, sizeof app_end, "exited (code %d%s)", WEXITSTATUS(status), WEXITSTATUS(status) == 127 ? ": program not found" : "");
        LOG("app %s\n", app_end);
        app_pid = 0;
    }
}

struct process {
    pid_t pid, parent, group;
    long cpu; // le temps de calcul, en centièmes de seconde
};

// Tous les programmes lancés sous nous : l'app, ceux qu'elle a lancés, ceux passés en fond. Rend leur nombre.
static int our_processes(struct process *ours, int max) {
    static struct process all[65536];
    int count = 0, found = 0;
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *entry;
    while ((entry = readdir(d)) && count < 65536) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        char path[300], text[512];
        snprintf(path, sizeof path, "/proc/%s/stat", entry->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, text, sizeof text - 1);
        close(fd);
        text[n > 0 ? n : 0] = 0;
        char *after = strrchr(text, ')'); // le nom du programme, entre parenthèses, peut contenir des espaces
        struct process *p = &all[count];
        long user, system;
        p->pid = atoi(entry->d_name);
        if (after && sscanf(after + 1, " %*c %d %d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &p->parent, &p->group,
                            &user, &system) == 4) {
            p->cpu = user + system;
            count++;
        }
    }
    closedir(d);
    // Nos enfants, puis les enfants de ceux-là, etc.
    for (int i = 0; i < count && found < max; i++)
        if (all[i].parent == getpid()) ours[found++] = all[i];
    for (int k = 0; k < found; k++)
        for (int i = 0; i < count && found < max; i++)
            if (all[i].parent == ours[k].pid) ours[found++] = all[i];
    return found;
}

#define OURS_MAX 256

// Arrête l'app et tout ce qu'elle a lancé, même passé en fond (setsid) : SIGTERM, puis SIGKILL après une seconde.
static void stop_app(void) {
    // Débloque une attente de l'encre en cours : sinon l'arrêt attendrait jusqu'à 3 s.
    pthread_mutex_lock(&q_lock);
    app_stopping = 1;
    pthread_cond_broadcast(&q_done);
    pthread_mutex_unlock(&q_lock);
    for (int i = 0; i < 60; i++) {
        struct process ours[OURS_MAX];
        int n = our_processes(ours, OURS_MAX);
        if (!n) break;
        for (int k = 0; k < n && (i == 0 || i >= 20); k++) kill(ours[k].pid, i == 0 ? SIGTERM : SIGKILL);
        SDL_Delay(i == 0 ? 10 : 50);
        reap();
    }
}

// Le wifi coupé : les connexions en cours lâchent aussi.
static void cut_connections(void) {
    struct process ours[OURS_MAX];
    int n = our_processes(ours, OURS_MAX);
    for (int k = 0; k < n; k++) {
        char dir[64];
        snprintf(dir, sizeof dir, "/proc/%d/fd", ours[k].pid);
        DIR *d = opendir(dir);
        int process = syscall(SYS_pidfd_open, ours[k].pid, 0);
        struct dirent *entry;
        while (d && process >= 0 && (entry = readdir(d))) {
            char target[64];
            ssize_t length = readlinkat(dirfd(d), entry->d_name, target, sizeof target);
            if (length < 8 || strncmp(target, "socket:[", 8)) continue;
            int s = syscall(SYS_pidfd_getfd, process, atoi(entry->d_name), 0), domain = 0;
            socklen_t size = sizeof domain;
            if (s < 0) continue;
            getsockopt(s, SOL_SOCKET, SO_DOMAIN, &domain, &size);
            if (domain == AF_INET || domain == AF_INET6) shutdown(s, SHUT_RDWR);
            close(s);
        }
        if (d) closedir(d);
        if (process >= 0) close(process);
    }
}

// ---------------------------------------------------------------------------
// Le tactile : la souris devient un doigt, avec les axes de la vraie dalle
// ---------------------------------------------------------------------------

static void send_to(int fd, uint16_t type, uint16_t code, int32_t value) {
    struct timespec ts;
    clock_gettime(fd == touch_w ? touch_clock : buttons_clock, &ts);
    struct input_event ev = {.type = type, .code = code, .value = value};
    ev.input_event_sec = ts.tv_sec;
    ev.input_event_usec = ts.tv_nsec / 1000;
    if (write(fd, &ev, sizeof ev) < 0 && errno == EAGAIN) {} // l'app ne lit pas : on perd l'événement
}

static void send_event(uint16_t type, uint16_t code, int32_t value) {
    send_to(touch_w, type, code, value);
}

static void press(int code, int down) {
    send_to(buttons_w, EV_KEY, code, down);
    send_to(buttons_w, EV_SYN, SYN_REPORT, 0);
}

static int finger_down, tracking_id, last_raw_x = -1, last_raw_y = -1;

// Sur la Libra Colour, la dalle envoie X et Y échangés, et l'axe Y de l'écran inversé.
static void touch(float sx, float sy, int down_now) {
    int x = sx < 0 ? 0 : sx >= W ? W - 1 : (int)sx;
    int y = sy < 0 ? 0 : sy >= H ? H - 1 : (int)sy;
    int raw_x = (H - 1) - y, raw_y = x;

    send_event(EV_ABS, ABS_MT_SLOT, 0); // le doigt au slot 0, le stylet au 1
    if (down_now && !finger_down) {
        send_event(EV_ABS, ABS_MT_TRACKING_ID, tracking_id++ & 0xffff);
        send_event(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
        send_event(EV_ABS, ABS_MT_POSITION_X, raw_x);
        send_event(EV_ABS, ABS_MT_POSITION_Y, raw_y);
        send_event(EV_ABS, ABS_MT_PRESSURE, 128);
        send_event(EV_KEY, BTN_TOUCH, 1);
        send_event(EV_SYN, SYN_REPORT, 0);
    } else if (down_now && finger_down) {
        if (raw_x == last_raw_x && raw_y == last_raw_y) return;
        if (raw_x != last_raw_x) send_event(EV_ABS, ABS_MT_POSITION_X, raw_x);
        if (raw_y != last_raw_y) send_event(EV_ABS, ABS_MT_POSITION_Y, raw_y);
        send_event(EV_SYN, SYN_REPORT, 0);
    } else if (!down_now && finger_down) {
        send_event(EV_ABS, ABS_MT_TRACKING_ID, -1);
        send_event(EV_KEY, BTN_TOUCH, 0);
        send_event(EV_SYN, SYN_REPORT, 0);
    }
    finger_down = down_now;
    last_raw_x = raw_x;
    last_raw_y = raw_y;
}

// Le stylet (MPP, comme sur la Libra Colour) : un contact multi-touch avec ABS_MT_TOOL_TYPE =
// MT_TOOL_PEN, au slot 1 ; à portée, il envoie à chaque trame la position, la pression (0 en
// survol) et la distance (PEN_HOVER en survol, 0 posé). Le bouton latéral, une bascule
// à deux moitiés (le Metapen M1) : BTN_STYLUS et BTN_STYLUS2.
static int pen_in_range, pen_button;

// Une trame du stylet en (sx, sy) : pressure de 0 à 1 (0 : en survol).
static void pen(float sx, float sy, float pressure, int button) {
    int x = sx < 0 ? 0 : sx >= W ? W - 1 : (int)sx;
    int y = sy < 0 ? 0 : sy >= H ? H - 1 : (int)sy;
    send_event(EV_ABS, ABS_MT_SLOT, 1);
    if (!pen_in_range) send_event(EV_ABS, ABS_MT_TRACKING_ID, tracking_id++ & 0xffff);
    send_event(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PEN);
    send_event(EV_ABS, ABS_MT_POSITION_X, (H - 1) - y);
    send_event(EV_ABS, ABS_MT_POSITION_Y, x);
    send_event(EV_ABS, ABS_MT_PRESSURE, (int)(pressure * PEN_PRESSURE_MAX));
    send_event(EV_ABS, ABS_MT_DISTANCE, pressure > 0 ? 0 : PEN_HOVER);
    // button : les moitiés du bouton tenues, 1 : BTN_STYLUS, 2 : BTN_STYLUS2 (3 : les deux).
    if ((button ^ pen_button) & 1) send_event(EV_KEY, BTN_STYLUS, button & 1);
    if ((button ^ pen_button) & 2) send_event(EV_KEY, BTN_STYLUS2, (button & 2) != 0);
    send_event(EV_SYN, SYN_REPORT, 0);
    pen_in_range = 1;
    pen_button = button;
}

// Le stylet s'éloigne : hors de portée.
static void pen_leave(void) {
    if (!pen_in_range) return;
    send_event(EV_ABS, ABS_MT_SLOT, 1);
    send_event(EV_ABS, ABS_MT_TRACKING_ID, -1);
    if (pen_button & 1) send_event(EV_KEY, BTN_STYLUS, 0);
    if (pen_button & 2) send_event(EV_KEY, BTN_STYLUS2, 0);
    send_event(EV_SYN, SYN_REPORT, 0);
    pen_in_range = pen_button = 0;
}

// ---------------------------------------------------------------------------
// L'encre : ce que la dalle affiche, avec ses défauts
// ---------------------------------------------------------------------------
//
// Mesurés (voir waveform_info) : la durée d'un rafraîchissement selon le mode, et le ghosting, la part de
// l'ancienne image qui reste après un rafraîchissement sans flash.
// Estimées, à calibrer sur la vraie Kobo :
//   - teinte du papier et de l'encre (ni blanc pur, ni noir pur) ;
//   - couleurs Kaleido 3 : ternes, et deux fois moins fines que le noir et blanc.
// L'option --ideal coupe tous ces défauts.

static int ideal;

struct waveform_info {
    int ms;      // durée du rafraîchissement
    float ghost; // part de l'ancienne image qui reste
};

// Les durées : mesurées sur la Libra Colour (tout l'écran, firmware 4.42) ; A2 et GLR16 d'après kobo-os
// (lib/screen.h, lib/display.c), mesurées depuis.
// Les traces : celles mesurées à la caméra par kobo-os (lib/display.c, au plus fort), en niveaux de gris sur 15 :
// DU 0,4, GL16 0,3, GLR16 0,19. A2 : pas mesurée ; il en laisse plus que DU, ici le double.
static struct waveform_info waveform_info(int waveform) {
    switch (waveform) {
    case WF_A2: return (struct waveform_info){120, 0.8f / 15};
    case WF_DU: return (struct waveform_info){260, 0.4f / 15};
    case WF_GL16: return (struct waveform_info){385, 0.3f / 15}; // pour du texte sur blanc
    case WF_GLR16: return (struct waveform_info){530, 0.19f / 15}; // REAGL : moins de traces que GL16
    case WF_GLKW16: return (struct waveform_info){390, 0.19f / 15};
    case WF_GLRC16: return (struct waveform_info){690, 0.19f / 15};
    // GC : chaque pixel qui change repasse par le noir et le blanc, le moins de traces (FBInk).
    case WF_GCC16: return (struct waveform_info){670, 0.01f};
    case WF_INIT: return (struct waveform_info){1000, 0};
    default: return (struct waveform_info){477, 0.01f}; // GC16, GCK16, AUTO
    }
}

static const int PAPER[3] = {228, 226, 218}; // le blanc : un gris clair, un peu chaud
static const int INK[3] = {34, 34, 38};      // le noir : un gris très foncé
#define SATURATION 0.55f                     // les couleurs Kaleido sont ternes
#define GHOST_MAX 60                         // traces maximales, en niveaux de gris (sur 255)

static uint8_t last_level[W * H]; // le gris visé au dernier rafraîchissement, par pixel
static int16_t ghost[W * H];      // l'écart entre ce qui est affiché et la cible, par pixel
static uint8_t raw[W * H];        // 1 : affiché sans traitement couleur (HWTCON_FLAG_CFA_SKIP)

static int effective_waveform(const struct hwtcon_update_data *u) {
    return (u->flags & HWTCON_FLAG_FORCE_A2_OUTPUT) ? WF_A2 : (int)u->waveform_mode;
}

static int is_color(int waveform) { return waveform == WF_GCC16 || waveform == WF_GLRC16; }

// Un rafraîchissement complet flashe, sauf en mode rapide (DU, A2).
static int flashes(const struct hwtcon_update_data *u) {
    int waveform = effective_waveform(u);
    return u->update_mode == UPDATE_MODE_FULL && waveform != WF_DU && waveform != WF_A2;
}

static int clip(const struct hwtcon_update_data *u, SDL_Rect *r) {
    if (u->left >= W || u->top >= H) return 0;
    r->x = u->left;
    r->y = u->top;
    r->w = u->width > (uint32_t)(W - r->x) ? W - r->x : (int)u->width;
    r->h = u->height > (uint32_t)(H - r->y) ? H - r->y : (int)u->height;
    return r->w > 0 && r->h > 0;
}

static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static int luma(uint32_t px) {
    return ((px & 0xff) * 299 + ((px >> 8) & 0xff) * 587 + ((px >> 16) & 0xff) * 114) / 1000;
}
static int levels16(int v) { return (v >> 4) * 17; } // le driver garde les 4 bits du haut

// Devant chaque pixel de la dalle (Kaleido 3), un filtre rouge (0), vert (1) ou bleu (2), en diagonales
// (mesuré, kobo-os lib/display_prepare.c).
static int filter_of(int x, int y) { return (x + y + 1) % 3; }

// La couleur que l'œil voit en (x, y) quand l'app a écrit elle-même dans chaque pixel la valeur de sa composante :
// la moyenne de chaque composante sur 3x3 pixels, moins le motif des filtres. Un trait horizontal ou vertical noir
// reste noir et net : chaque ligne et chaque colonne des 3x3 a une fois chaque filtre.
// known : les pixels qui comptent. saturation : 1, la couleur entière.
static void behind_filters(const uint8_t *value, const uint8_t *known, int x, int y, float saturation, int c[3]) {
    int sum[3] = {0, 0, 0}, count[3] = {0, 0, 0}, v = value[y * W + x];
    c[0] = c[1] = c[2] = v;
    for (int yy = y ? y - 1 : 0; yy <= y + 1 && yy < H; yy++)
        for (int xx = x ? x - 1 : 0; xx <= x + 1 && xx < W; xx++) {
            if (!known[yy * W + xx]) continue;
            int k = filter_of(xx, yy);
            sum[k] += value[yy * W + xx];
            count[k]++;
        }
    if (!count[0] || !count[1] || !count[2]) return;
    float mean[3], grey = 0;
    for (int i = 0; i < 3; i++) grey += (mean[i] = (float)sum[i] / count[i]) / 3;
    for (int i = 0; i < 3; i++) c[i] = (int)(v - mean[filter_of(x, y)] + grey + saturation * (mean[i] - grey) + 0.5f);
}

// Une valeur de 0 (noir) à 255 (blanc) -> la couleur réelle de l'encre et du papier.
static uint32_t tone(int r, int g, int b) {
    int c[3] = {clamp255(r), clamp255(g), clamp255(b)};
    if (!ideal)
        for (int i = 0; i < 3; i++) c[i] = INK[i] + (PAPER[i] - INK[i]) * c[i] / 255;
    return (uint32_t)(c[0] << 16 | c[1] << 8 | c[2]);
}

// ---------------------------------------------------------------------------
// Le pilotage : un autre programme (emuctl) touche, appuie et capture l'écran
// ---------------------------------------------------------------------------
// Un tube nommé, $XDG_RUNTIME_DIR/kobo-emu.ctl, une commande par ligne :
//   tap X Y                      un toucher (en pixels de l'écran)
//   swipe X1 Y1 X2 Y2 [MS]       un glissé, 300 ms par défaut
//   press forward|back|power     un bouton de page, ou le bouton de marche
//   key forward|back down|up     un bouton de page enfoncé ou relâché, sans limite : deux tenus en même temps
//                                (les jeux à deux)
//   screenshot FICHIER.ppm [clean]
//                                ce que l'encre affiche en ce moment (traces comprises) ; clean : ce que
//                                l'app a dessiné, net
//   pen X1 Y1 X2 Y2 [MS] [P1 P2] [BOUTON]
//                                un trait au stylet : la pression va de P1 à P2 (0..1, 0,5 par
//                                défaut), BOUTON : 1 BTN_STYLUS tenu, 2 BTN_STYLUS2 ; en survol
//                                avant et après
//   click X Y BOUTON [N]         le stylet en survol en X Y, N clics (1 par défaut) du bouton
//                                (1 ou 2, comme pour pen) : 60 ms appuyé, 120 ms entre deux
//   hover X Y MS                 le stylet en survol, immobile, pendant MS ms (un swipe en même
//                                temps : la paume)
//   wait [CALME [MAX]]           attend que l'écran ne bouge plus depuis CALME ms (700), au plus MAX ms (10000)
//   wifi on|off                  le réseau, rétabli ou coupé (les connexions en cours aussi)
//   battery 0..100               le niveau de la batterie
//   charger on|pc|off            branchée à un chargeur, au port USB d'un ordinateur, débranchée
//   headset on|off               le casque Bluetooth : allumé et connecté, ou parti
//   stop                         arrête l'app, ce qu'elle a lancé, et l'émulateur
// « @TUBE commande » : la réponse, une ligne, est écrite dans ce tube nommé quand la commande est finie : son
// premier mot dit ok, timeout (wait : le délai est passé), dead (l'app est arrêtée) ou error.

static char control_path[PATH_MAX];
static ino_t control_ino;
static volatile sig_atomic_t quit_signal; // SIGTERM ou SIGINT reçu : on ferme proprement

static void on_quit_signal(int sig) {
    quit_signal = sig;
}

static int control_fd = -1;
static struct {
    int active;
    float x0, y0, x1, y1;
    Uint64 start, duration;
} gesture;

// Le trait (ou le survol) du stylet en cours, piloté.
static struct {
    int active, hover_only, button;
    float x0, y0, x1, y1, p0, p1;
    Uint64 start, duration;
} pen_gesture;

// Un bouton tenu par le pilotage (« press forward 500 ») : relâché à son heure.
static int held_code;
static Uint64 held_until;

static void control_open(void) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    snprintf(control_path, sizeof control_path, "%s/kobo-emu.ctl", dir ? dir : "/tmp");
    unlink(control_path);
    if (mkfifo(control_path, 0600) < 0) {
        perror(control_path);
        return;
    }
    // O_RDWR : le tube reste ouvert même quand personne n'écrit.
    control_fd = open(control_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fstat(control_fd, &st) == 0) control_ino = st.st_ino;
    LOG("control: %s\n", control_path);
}

// Retire le tube, sauf si un émulateur lancé depuis a pris sa place.
static void control_close(void) {
    struct stat st;
    if (control_fd >= 0 && stat(control_path, &st) == 0 && st.st_ino == control_ino) unlink(control_path);
}

// Répond à une commande (« @TUBE … »). Sans tube : au journal, si ça s'est mal passé.
__attribute__((format(printf, 2, 3))) static void answer(const char *fifo, const char *format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof line - 1, format, args);
    va_end(args);
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    if (!fifo[0]) {
        if (strncmp(line, "ok", 2)) LOG("control: %s\n", line);
        return;
    }
    line[n++] = '\n';
    int fd = open(fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || write(fd, line, n) != n) LOG("control: cannot answer in %s\n", fifo);
    if (fd >= 0) close(fd);
}

// Ce que l'app a dessiné (/dev/fb0), sans l'encre : ni traces, ni papier gris. Un pixel gris est la valeur d'une
// composante, vue à travers son filtre ; un pixel en couleur est pris tel quel.
// La couleur des filtres, seulement là où il y a une image : autour, un pixel sur quatre est un vrai gris, ou un sur
// seize est seul de sa couleur (tramé). Ailleurs, un trait fin en diagonale (la flèche retour) sortirait rouge ou vert.
#define AROUND 8
static uint32_t *drawing(void) {
    size_t n = (size_t)W * H;
    uint32_t *out = malloc(n * 4);
    uint8_t *value = malloc(n), *grey = malloc(n);
    int *image = calloc((W + 1) * (H + 1), sizeof *image); // les pixels d'image au-dessus et à gauche de chaque point
    if (!out || !value || !grey || !image) {
        free(out), free(value), free(grey), free(image);
        return NULL;
    }
    for (size_t p = 0; p < n; p++) {
        uint32_t px = fb[p];
        value[p] = px & 0xff;
        grey[p] = value[p] == ((px >> 8) & 0xff) && value[p] == ((px >> 16) & 0xff);
        out[p] = (px & 0xff) << 16 | (px & 0xff00) | ((px >> 16) & 0xff);
    }
#define ABOVE(x, y) image[(y) * (W + 1) + (x)]
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const uint8_t *v = &value[y * W + x];
            int alone = x > 0 && x < W - 1 && y > 0 && y < H - 1 && v[-1] != *v && v[1] != *v && v[-W] != *v && v[W] != *v;
            ABOVE(x + 1, y + 1) = ABOVE(x, y + 1) + ABOVE(x + 1, y) - ABOVE(x, y) + (alone ? 4 : *v != 0 && *v != 255);
        }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int left = x > AROUND ? x - AROUND : 0, right = x + AROUND < W ? x + AROUND : W, c[3];
            int top = y > AROUND ? y - AROUND : 0, bottom = y + AROUND < H ? y + AROUND : H;
            int found = ABOVE(right, bottom) - ABOVE(left, bottom) - ABOVE(right, top) + ABOVE(left, top);
            if (!grey[y * W + x] || found * 4 < (right - left) * (bottom - top)) continue;
            behind_filters(value, grey, x, y, 1, c);
            out[y * W + x] = clamp255(c[0]) << 16 | clamp255(c[1]) << 8 | clamp255(c[2]);
        }
#undef ABOVE
    free(value), free(grey), free(image);
    return out;
}

// Écrit d'abord FICHIER.part, puis le renomme : qui attend FICHIER le reçoit entier. 0 si ok.
static int screenshot(const char *path, int clean) {
    char part[PATH_MAX + 8];
    snprintf(part, sizeof part, "%s.part", path);
    uint32_t *drawn = clean ? drawing() : NULL;
    const uint32_t *image = clean ? drawn : panel;
    FILE *f = image ? fopen(part, "wb") : NULL;
    if (!f) {
        LOG("cannot save the screenshot: %s (%s)\n", path, strerror(errno));
        free(drawn);
        return -1;
    }
    fprintf(f, "P6 %d %d 255\n", W, H);
    for (int i = 0; i < W * H; i++) {
        uint8_t rgb[3] = {image[i] >> 16, image[i] >> 8, image[i]};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    free(drawn);
    return rename(part, path);
}

// ---------------------------------------------------------------------------
// L'état de la liseuse, changé pendant l'essai : wifi, batterie, chargeur, casque
// ---------------------------------------------------------------------------

// Écrit un fichier de notre copie de rootfs/, d'un coup (renommé) : l'app ne le lit jamais à moitié écrit.
__attribute__((format(printf, 2, 3))) static void write_state(const char *name, const char *format, ...) {
    char path[PATH_MAX + 128], part[PATH_MAX + 140];
    snprintf(path, sizeof path, "%s/%s", rootfs, name);
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "w");
    if (!f) {
        LOG("cannot write %s (%s)\n", path, strerror(errno));
        return;
    }
    va_list args;
    va_start(args, format);
    vfprintf(f, format, args);
    va_end(args);
    fclose(f);
    rename(part, path);
}

static void remove_state(const char *name) {
    char path[PATH_MAX + 128];
    snprintf(path, sizeof path, "%s/%s", rootfs, name);
    unlink(path);
}

#define BATTERY "sys/class/power_supply/bd71827_bat/"
static int battery_level = 100;
static enum { UNPLUGGED, WALL_CHARGER, PC_PORT } charger;

// La tension et le courant qui vont avec le niveau : kobo-os montre le plus haut de la jauge et de ce qu'il déduit
// de la tension (lib/status.c, d'où viennent ces tables du driver).
static void update_battery(void) {
    static const int ocv[] = {4400000, 4387283, 4333795, 4279773, 4224246, 4169662, 4117493, 4068692,
                              4023949, 3982687, 3931147, 3887223, 3857455, 3835101, 3816777, 3801194,
                              3783395, 3761440, 3736508, 3710244, 3680065, 3579898}; // à vide, de 105 % à 0, tous les 5
    static const int end_ma[] = {350, 322, 295, 267, 240, 212, 185, 157, 130, 102, 75}; // en fin de charge, de 90 à 100 %
    int i = (109 - battery_level) / 5, low = 105 - 5 * i;
    int uv = ocv[i] + (ocv[i - 1] - ocv[i]) * (battery_level - low) / 5;
    int ua = charger ? 500000 : -162000; // branchée : 500 mA (USB) ; sinon : la page allumée, le wifi (README de kobo-os)
    if (charger && battery_level >= 90) uv = 4400000, ua = end_ma[battery_level - 90] * 1000;
    else uv += ua / 5; // la chute dans la batterie : 0,2 ohm
    write_state(BATTERY "capacity", "%d\n", battery_level);
    write_state(BATTERY "voltage_now", "%d\n", uv);
    write_state(BATTERY "current_now", "%d\n", ua);
    write_state(BATTERY "status", "%s\n", !charger ? "Discharging" : battery_level == 100 ? "Full" : "Charging");
    write_state("sys/class/power_supply/bd71827_ac/online", "%d\n", charger); // 2 : le port USB d'un ordinateur
    write_state("sys/class/extcon/extcon0/state", "USB=%d\nUSB_HOST=0\n", charger == PC_PORT);
}

// Une commande de l'état : 1 si c'en est une (et qu'elle est bonne).
static int state_command(const char *line) {
    char word[16];
    int n;
    if (!strcmp(line, "wifi off")) {
        write_state("wifi-off", "%s", "");
        cut_connections();
    } else if (!strcmp(line, "wifi on")) {
        // Tout ce qui le coupe (wifi_down), le réglage de l'app compris.
        remove_state("wifi-off");
        remove_state("tmp/kobo-os-wifi-off");
        remove_state("tmp/kobo-os-wifi-pause");
    } else if (sscanf(line, "battery %d", &n) == 1 && n >= 0 && n <= 100) {
        battery_level = n;
        update_battery();
    } else if (sscanf(line, "charger %15s", word) == 1 && (!strcmp(word, "on") || !strcmp(word, "pc") || !strcmp(word, "off"))) {
        charger = !strcmp(word, "on") ? WALL_CHARGER : !strcmp(word, "pc") ? PC_PORT : UNPLUGGED;
        update_battery();
    } else if (!strcmp(line, "headset on")) { // l'état du casque : voir rootfs/bin/bt.sh
        write_state("tmp/kobo-os-bt-on", "%s", "");
        remove_state("bluetooth/away");
        write_state("bluetooth/paired", "%s", "");
        write_state("bluetooth/connected", "%s", "");
    } else if (!strcmp(line, "headset off")) {
        write_state("bluetooth/away", "%s", "");
        remove_state("bluetooth/connected");
    } else {
        return 0;
    }
    LOG("%s\n", line);
    return 1;
}

// ---------------------------------------------------------------------------
// Attendre que l'écran soit stable
// ---------------------------------------------------------------------------
// Stable : l'app a dessiné, plus rien ne bouge (l'encre, un geste), et l'app ne calcule pas (un livre qui
// s'ouvre travaille une seconde sans rien afficher), depuis CALME ms. Une app qui attend le réseau, elle, a l'air
// calme : demander un CALME plus long.

#define CPU_SAMPLE_MS 100 // on regarde le temps de calcul de l'app à ce rythme…
#define CPU_BUSY 2        // … et elle travaille à partir de 20 ms sur 100 (un livre audio en joue 1 ou 2)
#define WAITS_MAX 16
static struct {
    char fifo[PATH_MAX];
    int calm, most;
    Uint64 start;
} waits[WAITS_MAX];
static int waiting; // les attentes en cours

static void wait_start(const char *fifo, int calm, int most) {
    if (waiting == WAITS_MAX) {
        answer(fifo, "error too many waits at the same time");
        return;
    }
    snprintf(waits[waiting].fifo, sizeof waits[waiting].fifo, "%s", fifo);
    waits[waiting].calm = calm, waits[waiting].most = most;
    waits[waiting++].start = SDL_GetTicks();
}

// L'app (son groupe : pas ce qu'elle a passé en fond, un téléchargement par exemple) calcule-t-elle ?
static void watch_cpu(Uint64 now) {
    static Uint64 sampled;
    static long before;
    if (now - sampled < CPU_SAMPLE_MS) return;
    struct process ours[OURS_MAX];
    int n = our_processes(ours, OURS_MAX);
    long cpu = 0;
    for (int k = 0; k < n; k++)
        if (ours[k].group == app_pid) cpu += ours[k].cpu;
    // Un relevé trop vieux ne dit rien ; un total qui baisse : un programme vient de finir.
    if (now - sampled < 3 * CPU_SAMPLE_MS && (cpu < before || cpu - before >= CPU_BUSY)) last_activity = now;
    sampled = now;
    before = cpu;
}

static void wait_step(void) {
    if (!waiting) return;
    Uint64 now = SDL_GetTicks();
    watch_cpu(now);
    pthread_mutex_lock(&q_lock);
    int drew = app_drew;
    pthread_mutex_unlock(&q_lock);
    for (int i = 0; i < waiting;) {
        int spent = (int)(now - waits[i].start);
        // Au moins deux relevés du calcul avant de croire l'app calme.
        if (!app_pid) answer(waits[i].fifo, "dead app %s", app_end);
        else if (drew && now - last_activity >= (Uint64)waits[i].calm && spent >= 5 * CPU_SAMPLE_MS / 2)
            answer(waits[i].fifo, "ok screen still (%d ms)", spent);
        else if (spent >= waits[i].most)
            answer(waits[i].fifo, "timeout %s after %d ms", drew ? "the screen is still changing" : "the app has shown nothing", spent);
        else {
            i++;
            continue;
        }
        waits[i] = waits[--waiting];
    }
}

static int stop_asked;               // « stop » reçu
static char stop_fifo[PATH_MAX];     // sa réponse, une fois tout arrêté

static void control_command(const char *line) {
    float a, b, c, d;
    char fifo[PATH_MAX] = ""; // où répondre
    if (line[0] == '@') {
        int n = (int)strcspn(line + 1, " ");
        snprintf(fifo, sizeof fifo, "%.*s", n, line + 1);
        line += 1 + n + (line[1 + n] == ' ');
    }
    if (!strncmp(line, "wait", 4) && (!line[4] || line[4] == ' ')) { // seule à ne pas compter comme une activité
        int calm = 700, most = 10000;
        sscanf(line, "wait %d %d", &calm, &most);
        wait_start(fifo, calm, most);
        return;
    }
    last_activity = SDL_GetTicks();
    int ms = 300, hold = 0; // hold : combien de temps un bouton reste appuyé
    char word[PATH_MAX];
    int new_gesture = !strncmp(line, "tap ", 4) || !strncmp(line, "swipe ", 6);
    if (new_gesture && gesture.active) { // le geste en cours finit d'abord : le doigt se lève
        touch(gesture.x1, gesture.y1, 0);
        gesture.active = 0;
    }
    if (sscanf(line, "tap %f %f", &a, &b) == 2) {
        gesture = (typeof(gesture)){1, a, b, a, b, SDL_GetTicks(), 100};
    } else if (sscanf(line, "swipe %f %f %f %f %d", &a, &b, &c, &d, &ms) >= 4) {
        gesture = (typeof(gesture)){1, a, b, c, d, SDL_GetTicks(), ms > 0 ? ms : 1};
    } else if (sscanf(line, "press %15s %d", word, &hold) >= 1 &&
               (!strcmp(word, "forward") || !strcmp(word, "back") || !strcmp(word, "power"))) {
        int code = !strcmp(word, "forward") ? BUTTON_FORWARD : !strcmp(word, "back") ? BUTTON_BACK : KEY_POWER;
        if (held_code) press(held_code, 0);
        press(code, 1);
        held_code = code; // relâché au prochain tour, ou après ms
        held_until = SDL_GetTicks() + (hold > 0 ? (Uint64)hold : 0);
    } else if (sscanf(line, "key %15s %15s", word, word + 16) == 2 &&
               (!strcmp(word, "forward") || !strcmp(word, "back"))) {
        press(!strcmp(word, "forward") ? BUTTON_FORWARD : BUTTON_BACK, !strcmp(word + 16, "down"));
    } else if (!strncmp(line, "pen ", 4) || !strncmp(line, "hover ", 6)) {
        float p0 = 0.5f, p1 = 0.5f;
        int button = 0, hover = line[0] == 'h';
        int n = hover ? sscanf(line, "hover %f %f %d", &a, &b, &ms)
                      : sscanf(line, "pen %f %f %f %f %d %f %f %d", &a, &b, &c, &d, &ms, &p0, &p1, &button);
        if (n < (hover ? 3 : 4)) {
            answer(fifo, "error incomplete command: %s", line);
            return;
        }
        if (hover) c = a, d = b, p0 = p1 = 0;
        pen_gesture = (typeof(pen_gesture)){1, hover, button, a, b, c, d, p0, p1, SDL_GetTicks(), ms > 0 ? ms : 1};
        pen(a, b, 0, button); // d'abord en survol
    } else if (!strncmp(line, "click ", 6) && sscanf(line, "click %f %f %d", &a, &b, &hold) == 3) {
        // Tout de suite, sans geste : les clics durent moins d'une demi-seconde.
        int clicks = 1;
        sscanf(line, "click %*f %*f %*d %d", &clicks);
        pen(a, b, 0, 0);
        for (int i = 0; i < clicks; i++) {
            usleep(i ? 120000 : 50000);
            pen(a, b, 0, hold);
            usleep(60000);
            pen(a, b, 0, 0);
        }
        usleep(50000);
        pen_leave();
    } else if (sscanf(line, "screenshot %4095s", word) == 1) {
        if (screenshot(word, ends_with(line, " clean")) < 0) {
            answer(fifo, "error cannot save the screenshot: %s", word);
            return;
        }
    } else if (!strcmp(line, "stop")) {
        stop_asked = 1;
        snprintf(stop_fifo, sizeof stop_fifo, "%s", fifo);
        return;
    } else if (!state_command(line)) {
        answer(fifo, "error unknown command: %s", line);
        return;
    }
    VLOG("control: %s\n", line);
    answer(fifo, "ok");
}

static void control_poll(void) {
    static char buf[4096];
    static size_t len;
    ssize_t n;
    while (control_fd >= 0 && (n = read(control_fd, buf + len, sizeof buf - 1 - len)) > 0) {
        len += n;
        buf[len] = 0;
        char *start = buf, *end;
        while ((end = strchr(start, '\n'))) {
            *end = 0;
            if (*start) control_command(start);
            start = end + 1;
        }
        len -= start - buf;
        memmove(buf, start, len);
        if (len == sizeof buf - 1) len = 0; // une ligne trop longue : on l'oublie
    }
}

// Fait avancer le geste en cours. 1 s'il continue (la boucle doit tourner vite).
static int gesture_step(void) {
    if (held_code) {
        if (SDL_GetTicks() < held_until) return 1;
        press(held_code, 0);
        held_code = 0;
    }
    if (pen_gesture.active) {
        Uint64 t = SDL_GetTicks() - pen_gesture.start;
        if (t >= pen_gesture.duration) {
            pen(pen_gesture.x1, pen_gesture.y1, 0, 0); // levé, en survol, puis hors de portée
            pen_leave();
            pen_gesture.active = 0;
        } else {
            float k = (float)t / pen_gesture.duration;
            float p = pen_gesture.hover_only ? 0 : pen_gesture.p0 + k * (pen_gesture.p1 - pen_gesture.p0);
            if (!pen_gesture.hover_only && p < 0.01f) p = 0.01f; // posé : une pression
            pen(pen_gesture.x0 + k * (pen_gesture.x1 - pen_gesture.x0), pen_gesture.y0 + k * (pen_gesture.y1 - pen_gesture.y0),
                p, pen_gesture.button);
        }
        if (!gesture.active) return pen_gesture.active;
    }
    if (!gesture.active) return 0;
    Uint64 t = SDL_GetTicks() - gesture.start;
    if (t >= gesture.duration) {
        touch(gesture.x1, gesture.y1, 1);
        touch(gesture.x1, gesture.y1, 0);
        gesture.active = 0;
        return 0;
    }
    float k = (float)t / gesture.duration;
    touch(gesture.x0 + k * (gesture.x1 - gesture.x0), gesture.y0 + k * (gesture.y1 - gesture.y0), 1);
    return 1;
}

static void present(SDL_Renderer *renderer, SDL_Texture *texture) {
    SDL_SetRenderDrawColor(renderer, 40, 40, 40, 255);
    SDL_RenderClear(renderer);
    SDL_RenderTexture(renderer, texture, NULL, NULL);
    SDL_RenderPresent(renderer);
}

static void fill_panel(SDL_Texture *texture, SDL_Rect r, int level) {
    uint32_t c = tone(level, level, level);
    for (int y = r.y; y < r.y + r.h; y++)
        for (int x = r.x; x < r.x + r.w; x++) panel[y * W + x] = c;
    SDL_UpdateTexture(texture, &r, &panel[r.y * W + r.x], W * 4);
}

// L'image finale d'un rafraîchissement : la copie des pixels, avec le mode, le ghosting et les couleurs.
static uint32_t copied(const struct request *rq, int x, int y) {
    return rq->pixels[(y - rq->area.y) * rq->area.w + (x - rq->area.x)];
}

// Le tramage du driver vers 1 bit (flags & 0x1, dither_mode 0x30x) : après le traitement couleur,
// chaque composante devient noire ou blanche selon un seuil qui varie d'un pixel à l'autre.
// La couleur reste, tramée. 0x301 : un motif ordonné (Bayer 4x4) ; sinon, un bruit qui imite
// la diffusion d'erreur.
static int dithers_to_1bit(const struct hwtcon_update_data *u) {
    return (u->flags & 0x1) && (u->dither_mode & 0xf00) == 0x300;
}
static int dither_threshold(int mode, int x, int y) {
    static const int bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    if (mode == 0x301) return bayer[y & 3][x & 3] * 16 + 8;
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (int)((h >> 24) & 0xff);
}

static void show_update(SDL_Texture *texture, const struct request *rq) {
    const struct hwtcon_update_data *u = &rq->u;
    SDL_Rect r;
    if (!rq->pixels || !clip(u, &r)) return;
    int waveform = effective_waveform(u);
    float ghosting = ideal || flashes(u) ? 0 : waveform_info(waveform).ghost;
    int dithered = dithers_to_1bit(u), cfa = !(u->flags & HWTCON_FLAG_CFA_SKIP);

    for (int y = r.y; y < r.y + r.h; y++) {
        for (int x = r.x; x < r.x + r.w; x++) {
            int p = y * W + x;
            uint32_t px = copied(rq, x, y);
            int l = luma(px);
            int level = waveform == WF_INIT ? 255 : levels16(l); // 16 gris
            int bits[3] = {0, 0, 0}; // tramé : chaque composante, noire ou blanche
            if (dithered && waveform != WF_INIT) {
                int t = dither_threshold(u->dither_mode, x, y);
                for (int i = 0; i < 3; i++) bits[i] = (cfa ? (int)((px >> (8 * i)) & 0xff) : l) > t ? 255 : 0;
                level = (bits[0] * 299 + bits[1] * 587 + bits[2] * 114) / 1000;
            }
            // Le driver note l'état voulu de chaque pixel, même d'un gris que DU et A2 ne bougent pas.
            state_before[p] = state_now[p];
            state_now[p] = 2 * (level >> 4);
            // DU et A2 ne savent aller que vers le noir ou le blanc : un pixel dont la cible est
            // un gris (ou une couleur) n'est pas touché, il garde ce qu'il affichait (FBInk).
            // Tramé, chaque composante est déjà noire ou blanche.
            if (!dithered && (waveform == WF_DU || waveform == WF_A2) && level != 0 && level != 255) continue;

            // Ghosting : sans flash, le pixel n'atteint pas tout à fait sa cible,
            // une part de ce qu'il affichait reste. Un pixel qui ne change pas n'est pas
            // retouché : ses traces restent jusqu'au prochain flash.
            if (ghosting == 0) {
                ghost[p] = 0;
            } else if (level != last_level[p]) {
                int shown = last_level[p] + ghost[p];
                int g = (int)(ghosting * (shown - level));
                ghost[p] = g < -GHOST_MAX ? -GHOST_MAX : g > GHOST_MAX ? GHOST_MAX : g;
            }
            last_level[p] = level;
            raw[p] = !cfa;
            if (raw[p]) continue; // sa couleur dépend de ses voisins : plus bas

            int c[3] = {level, level, level};
            if (dithered && waveform != WF_INIT) {
                float saturation = ideal ? 1.0f : SATURATION;
                for (int i = 0; i < 3; i++) c[i] = level + (int)(saturation * (bits[i] - level));
            } else if (is_color(waveform)) {
                // Couleur : 16 niveaux par composante (4096 couleurs), ternes,
                // et calculée sur des carrés de 2x2 pixels (150 ppi au lieu de 300).
                float chroma[3] = {0, 0, 0};
                int count = 0;
                int bx = ideal ? x : x & ~1, by = ideal ? y : y & ~1, size = ideal ? 1 : 2;
                for (int yy = by; yy < by + size && yy < rq->area.y + rq->area.h; yy++)
                    for (int xx = bx; xx < bx + size && xx < rq->area.x + rq->area.w; xx++) {
                        uint32_t q = copied(rq, xx, yy);
                        int lq = luma(q);
                        chroma[0] += levels16(q & 0xff) - lq;
                        chroma[1] += levels16((q >> 8) & 0xff) - lq;
                        chroma[2] += levels16((q >> 16) & 0xff) - lq;
                        count++;
                    }
                float saturation = ideal ? 1.0f : SATURATION;
                for (int i = 0; i < 3; i++) c[i] = level + (int)(saturation * chroma[i] / count);
            }
            panel[p] = tone(c[0] + ghost[p], c[1] + ghost[p], c[2] + ghost[p]);
        }
    }
    for (int y = r.y; y < r.y + r.h; y++)
        for (int x = r.x; x < r.x + r.w; x++) {
            int p = y * W + x, c[3];
            if (!raw[p]) continue;
            behind_filters(last_level, raw, x, y, ideal ? 1.0f : SATURATION, c);
            panel[p] = tone(c[0] + ghost[p], c[1] + ghost[p], c[2] + ghost[p]);
        }
    SDL_UpdateTexture(texture, &r, &panel[r.y * W + r.x], W * 4);
}

// ---------------------------------------------------------------------------
// Les rafraîchissements en cours : ils prennent du temps, et deux zones qui
// se chevauchent passent l'une après l'autre (les autres en parallèle).
// ---------------------------------------------------------------------------

#define PMAX 64
struct pending {
    struct request rq;
    Uint64 start, end;
    int started, flash_white;
};
static struct pending pend[PMAX]; // protégé par q_lock
static int npend;

static int overlaps(const struct hwtcon_update_data *a, const struct hwtcon_update_data *b) {
    return a->left < b->left + b->width && b->left < a->left + a->width &&
           a->top < b->top + b->height && b->top < a->top + a->height;
}

// Une demande avec ce numéro est-elle encore en attente ou en cours ? (q_lock tenu)
static int marker_pending(uint32_t marker) {
    for (int i = q_head; i != q_tail; i = (i + 1) % QMAX)
        if (queue[i].u.update_marker == marker) return 1;
    for (int i = 0; i < npend; i++)
        if (pend[i].rq.u.update_marker == marker) return 1;
    return 0;
}

// Fait avancer les rafraîchissements. Rend le délai en ms avant la prochaine étape (-1 : rien en cours).
static int step_updates(SDL_Texture *texture, int *changed) {
    Uint64 now = SDL_GetTicks();
    int next = -1, finished = 0;
    pthread_mutex_lock(&q_lock);

    // Les nouvelles demandes rejoignent la liste.
    while (q_head != q_tail && npend < PMAX) {
        pend[npend++] = (struct pending){.rq = queue[q_head]};
        q_head = (q_head + 1) % QMAX;
    }

    // Démarrer : seulement si aucune zone en cours, ou demandée avant, ne la chevauche.
    for (int i = 0; i < npend; i++) {
        struct pending *p = &pend[i];
        if (p->started) continue;
        int blocked = 0;
        for (int j = 0; j < npend && !blocked; j++)
            if (j != i && (pend[j].started || j < i) && overlaps(&p->rq.u, &pend[j].rq.u)) blocked = 1;
        if (blocked) continue;
        p->started = 1;
        p->start = now;
        p->end = now + (ideal ? 0 : waveform_info(effective_waveform(&p->rq.u)).ms);
        SDL_Rect r;
        if (flashes(&p->rq.u) && clip(&p->rq.u, &r)) { // le flash commence en noir
            fill_panel(texture, r, 0);
            *changed = 1;
        }
    }

    // Avancer : le flash passe au blanc à mi-chemin, l'image apparaît à la fin.
    for (int i = 0; i < npend;) {
        struct pending *p = &pend[i];
        if (!p->started) {
            i++;
            continue;
        }
        Uint64 middle = p->start + (p->end - p->start) / 2;
        SDL_Rect r;
        if (flashes(&p->rq.u) && !p->flash_white && now >= middle && clip(&p->rq.u, &r)) {
            fill_panel(texture, r, 255);
            p->flash_white = 1;
            *changed = 1;
        }
        if (now >= p->end) {
            show_update(texture, &p->rq);
            free(p->rq.pixels);
            *changed = 1;
            finished = 1;
            memmove(&pend[i], &pend[i + 1], (npend - i - 1) * sizeof pend[0]);
            npend--;
            continue;
        }
        Uint64 t = flashes(&p->rq.u) && !p->flash_white ? middle : p->end;
        int wait = (int)(t - now);
        if (next < 0 || wait < next) next = wait;
        i++;
    }

    // Une zone vient de se libérer : celles qui l'attendaient peuvent démarrer tout de suite.
    if (npend) last_activity = now;
    if (finished) {
        last_activity = now;
        for (int i = 0; i < npend; i++)
            if (!pend[i].started) next = 0;
        pthread_cond_broadcast(&q_done);
    }
    pthread_mutex_unlock(&q_lock);
    return next;
}

// Surveille un dossier et ses sous-dossiers, sauf les dossiers cachés et build/
// (là où l'app est compilée : sinon chaque compilation relancerait l'app).
static void watch_tree(int inotify_fd, const char *dir) {
    inotify_add_watch(inotify_fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        if (entry->d_type != DT_DIR || entry->d_name[0] == '.' || !strcmp(entry->d_name, "build")) continue;
        char sub[4096];
        snprintf(sub, sizeof sub, "%s/%s", dir, entry->d_name);
        watch_tree(inotify_fd, sub);
    }
    closedir(d);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Le dossier de cet émulateur : une copie de rootfs/, effacée à la fin
// ---------------------------------------------------------------------------

static int remove_one(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st, (void)type, (void)ftw;
    return remove(path);
}

static void remove_tree(const char *dir) {
    nftw(dir, remove_one, 16, FTW_DEPTH | FTW_PHYS); // FTW_PHYS : un lien est effacé, pas ce qu'il montre
}

static int copy_file(const char *from, const char *to, mode_t mode) {
    int in = open(from, O_RDONLY | O_CLOEXEC), out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode), ok = in >= 0 && out >= 0;
    char buf[65536];
    ssize_t n;
    while (ok && (n = read(in, buf, sizeof buf)) != 0) ok = n > 0 && write(out, buf, n) == n;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return ok ? 0 : -1;
}

static int copy_tree(const char *from, const char *to) {
    DIR *d = opendir(from);
    if (!d || (mkdir(to, 0755) < 0 && errno != EEXIST)) {
        if (d) closedir(d);
        return -1;
    }
    int failed = 0;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char source[PATH_MAX], target[PATH_MAX];
        snprintf(source, sizeof source, "%s/%s", from, entry->d_name);
        snprintf(target, sizeof target, "%s/%s", to, entry->d_name);
        struct stat st;
        if (stat(source, &st) < 0) failed = 1;
        else if (!strcmp(entry->d_name, "mnt")) failed |= symlink(source, target) < 0; // tes livres : pas copiés, gardés
        else if (S_ISDIR(st.st_mode)) failed |= copy_tree(source, target) < 0;
        else failed |= copy_file(source, target, st.st_mode & 0777) < 0;
    }
    closedir(d);
    return failed ? -1 : 0;
}

// Copie original (rootfs/) dans $XDG_RUNTIME_DIR/kobo-emu.PID/, et y prépare le reste. 0 si ok.
static int make_rootfs(const char *original) {
    const char *base = getenv("XDG_RUNTIME_DIR");
    if (!base) base = "/tmp";
    // Les dossiers d'émulateurs tués (kill -9) avant d'avoir pu les effacer.
    DIR *d = opendir(base);
    struct dirent *entry;
    while (d && (entry = readdir(d))) {
        int pid;
        char old[PATH_MAX];
        if (sscanf(entry->d_name, "kobo-emu.%d", &pid) != 1 || kill(pid, 0) == 0 || errno != ESRCH) continue;
        snprintf(old, sizeof old, "%s/%s", base, entry->d_name);
        remove_tree(old);
    }
    if (d) closedir(d);

    snprintf(rootfs, sizeof rootfs, "%s/kobo-emu.%d", base, getpid());
    char path[PATH_MAX + 32];
    if (copy_tree(original, rootfs) < 0) {
        LOG("cannot copy %s to %s (%s)\n", original, rootfs, strerror(errno));
        return -1;
    }
    snprintf(path, sizeof path, "%s/tmp", rootfs);
    mkdir(path, 0700);
    snprintf(path, sizeof path, "%s/bluetooth", rootfs);
    mkdir(path, 0700);
    write_state("bluetooth/paired", "%s", ""); // un casque déjà appairé : le Bluetooth allumé, il se connecte
    snprintf(path, sizeof path, "%s/bin/gst-launch-1.0", rootfs);
    if (symlink(self, path) < 0) perror(path); // nous-mêmes : play_silently
    update_battery();
    LOG("files: %s\n", rootfs);
    return 0;
}

// ---------------------------------------------------------------------------
// La sortie audio : lancé sous le nom gst-launch-1.0, l'émulateur joue le rôle de celui de la Kobo
// ---------------------------------------------------------------------------

#define SOUND_DELAY_MS 400 // le son met ce temps à sortir (kobo-os, player.c)

// Avale le son de l'entrée (s16le) à la vitesse réelle, sans rien jouer. Finit avec lui, ou quand le casque part.
static int play_silently(int argc, char **argv) {
    int hz = 44100, channels = 2;
    for (int i = 1; i < argc; i++) {
        sscanf(argv[i], "sample-rate=%d", &hz);
        sscanf(argv[i], "num-channels=%d", &channels);
    }
    const char *dir = getenv("KOBO_EMU_DIR");
    char connected[PATH_MAX];
    snprintf(connected, sizeof connected, "%s/bluetooth/connected", dir ? dir : "");
    if (hz <= 0 || channels <= 0) return 1;
    long per_second = (long)hz * channels * 2, played = 0;
    static char sound[65536];
    size_t piece = per_second / 50 < (long)sizeof sound ? per_second / 50 : (long)sizeof sound; // 20 ms
    struct timespec start, now;
    usleep(SOUND_DELAY_MS * 1000);
    clock_gettime(CLOCK_MONOTONIC, &start);
    ssize_t n;
    while ((n = read(0, sound, piece)) > 0) {
        if (access(connected, F_OK) != 0) return 1;
        played += n;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long due = played * 1000 / per_second; // l'heure où ce morceau finit de jouer
        long spent = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (due > spent) usleep((due - spent) * 1000);
        else if (spent - due > 100) start = now, played = 0; // l'app n'a rien envoyé un moment : on repart d'ici
    }
    return 0;
}

static void usage(void) {
    fprintf(stderr, "usage: kobo-emu [--watch FOLDER] [--scale 0.75] [--ideal] [-v] -- command args...\n");
    exit(2);
}

int main(int argc, char **argv) {
    if (!strcmp(basename(argv[0]), "gst-launch-1.0")) return play_silently(argc, argv);
    const char *watch_dir = NULL;
    float scale = 0.75f;
    int i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        else if (!strcmp(argv[i], "--watch") && i + 1 < argc) watch_dir = argv[++i];
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atof(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--ideal")) ideal = 1;
        else usage();
    }
    if (i >= argc) usage();
    app_argv = &argv[i];

    // rootfs/ est à côté de l'exécutable.
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n < 0) return 1;
    self[n] = 0;
    char exe[PATH_MAX], original[PATH_MAX + 8];
    snprintf(exe, sizeof exe, "%s", self);
    snprintf(original, sizeof original, "%s/rootfs", dirname(exe));
    if (make_rootfs(original) < 0) return 1;

    // L'environnement de l'app : le nôtre, PRODUCT, comme sur la Kobo, et KOBO_EMU_DIR, pour nos scripts.
    // rootfs/bin passe en premier dans PATH : les outils de la Kobo imités (wpa_cli) sont trouvés avant ceux du PC.
    char path_env[PATH_MAX * 2];
    const char *path = getenv("PATH");
    snprintf(path_env, sizeof path_env, "%s/bin:%s", rootfs, path ? path : "/usr/bin:/bin");
    setenv("PATH", path_env, 1);
    setenv("PRODUCT", PRODUCT, 1);
    setenv("KOBO_EMU_DIR", rootfs, 1);
    prctl(PR_SET_CHILD_SUBREAPER, 1); // ce que l'app laisse derrière elle reste à nous : on l'arrêtera

    // L'écran : une mémoire partagée, blanche au départ.
    fb_fd = memfd_create("kobo-fb0", MFD_CLOEXEC);
    if (fb_fd < 0 || ftruncate(fb_fd, FB_SIZE) < 0) return 1;
    fb = mmap(NULL, FB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb == MAP_FAILED) return 1;
    for (int p = 0; p < STRIDE * H; p++) fb[p] = 0xffffffff;
    for (int p = 0; p < W * H; p++) panel[p] = tone(255, 255, 255);
    memset(last_level, 255, sizeof last_level);
    memset(state_now, 30, sizeof state_now); // blanc
    memset(state_before, 30, sizeof state_before);

    // Le tactile et les boutons : deux tubes.
    int t[2], b[2];
    if (pipe2(t, O_CLOEXEC) < 0 || pipe2(b, O_CLOEXEC) < 0) return 1;
    touch_r = t[0], touch_w = t[1], buttons_r = b[0], buttons_w = b[1];
    fcntl(touch_w, F_SETFL, O_NONBLOCK);
    fcntl(buttons_w, F_SETFL, O_NONBLOCK);
    struct stat st;
    fstat(touch_r, &st);
    touch_ino = st.st_ino;
    fstat(buttons_r, &st);
    buttons_ino = st.st_ino;

    // La fenêtre.
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOG("SDL: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("Kobo Libra Colour", (int)(W * scale), (int)(H * scale),
                                          SDL_WINDOW_RESIZABLE);
    SDL_Renderer *renderer = SDL_CreateRenderer(window, NULL);
    SDL_SetRenderLogicalPresentation(renderer, W, H, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    SDL_Texture *texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_XRGB8888,
                                             SDL_TEXTUREACCESS_STREAMING, W, H);
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
    SDL_UpdateTexture(texture, NULL, panel, W * 4);
    present(renderer, texture);
    wake_event = SDL_RegisterEvents(1);

    int inotify_fd = -1;
    if (watch_dir) {
        inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        watch_tree(inotify_fd, watch_dir);
        LOG("restarting on every save in %s (and its subfolders)\n", watch_dir);
    }

    control_open();
    // Nos propres gestionnaires : fermer proprement (et retirer le tube) sur SIGTERM ou Ctrl+C.
    struct sigaction quit = {.sa_handler = on_quit_signal};
    sigaction(SIGTERM, &quit, NULL);
    sigaction(SIGINT, &quit, NULL);
    start_app();

    int running = 1, wait_ms = 100;
    int pen_mode = 0;         // P : la souris devient le stylet
    float pen_pressure = 0.5f; // sa pression, à la molette
    while (running) {
        SDL_Event e;
        int changed = 0;
        if (SDL_WaitEventTimeout(&e, wait_ms)) {
            do {
                if (e.type == SDL_EVENT_QUIT) running = 0;
                else if (pen_mode && !pen_gesture.active &&
                         (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                          e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_WHEEL)) {
                    // Le stylet : survol sans bouton, posé avec le bouton gauche (la pression à la
                    // molette), le bouton droit tenu : BTN_STYLUS, celui du milieu : BTN_STYLUS2.
                    if (e.type == SDL_EVENT_MOUSE_WHEEL) {
                        pen_pressure += e.wheel.y > 0 ? 0.1f : -0.1f;
                        pen_pressure = pen_pressure < 0.05f ? 0.05f : pen_pressure > 1 ? 1 : pen_pressure;
                        LOG("pen: pressure %.0f %%\n", pen_pressure * 100);
                    } else {
                        SDL_ConvertEventToRenderCoordinates(renderer, &e);
                        float mx, my;
                        SDL_MouseButtonFlags state = SDL_GetMouseState(&mx, &my);
                        float x = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.x : e.button.x;
                        float y = e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.y : e.button.y;
                        int left = state & SDL_BUTTON_LMASK;
                        int button = ((state & SDL_BUTTON_RMASK) ? 1 : 0) | ((state & SDL_BUTTON_MMASK) ? 2 : 0);
                        pen(x, y, left ? pen_pressure : 0, button);
                    }
                } else if (pen_mode && e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE && !pen_gesture.active) {
                    pen_leave();
                } else if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_P) {
                    pen_mode = !pen_mode;
                    if (!pen_mode) pen_leave();
                    LOG("mouse: %s\n", pen_mode ? "the pen (P for the finger)" : "the finger");
                } else if ((e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                          e.type == SDL_EVENT_MOUSE_MOTION) && !gesture.active) {
                    // La souris fait le doigt, seulement bouton enfoncé : un simple survol ne touche
                    // rien (et ne lève pas le doigt d'un geste piloté).
                    SDL_ConvertEventToRenderCoordinates(renderer, &e);
                    if (e.type == SDL_EVENT_MOUSE_MOTION) {
                        if (e.motion.state & SDL_BUTTON_LMASK) touch(e.motion.x, e.motion.y, 1);
                    }
                    else if (e.button.button == SDL_BUTTON_LEFT)
                        touch(e.button.x, e.button.y, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                } else if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && !e.key.repeat) {
                    // Le clavier : les boutons de page.
                    SDL_Keycode k = e.key.key;
                    int code = k == SDLK_PAGEDOWN || k == SDLK_DOWN || k == SDLK_RIGHT ? BUTTON_FORWARD
                             : k == SDLK_PAGEUP || k == SDLK_UP || k == SDLK_LEFT  ? BUTTON_BACK
                             : k == SDLK_END || k == SDLK_POWER ? KEY_POWER : 0; // Fin : le bouton de marche
                    if (code) press(code, e.type == SDL_EVENT_KEY_DOWN);
                } else if (e.type == SDL_EVENT_WINDOW_RESIZED || e.type == SDL_EVENT_WINDOW_EXPOSED) {
                    changed = 1;
                }
            } while (SDL_PollEvent(&e));
        }

        // Les commandes du pilotage, et le geste en cours.
        control_poll();
        int gesturing = gesture_step();
        if (gesturing) last_activity = SDL_GetTicks();
        if (quit_signal || stop_asked) running = 0;

        // L'encre avance : démarrages, flashs, fins de rafraîchissement.
        int next = step_updates(texture, &changed);
        wait_ms = next < 0 || next > 100 ? 100 : next;
        if ((gesturing || waiting) && wait_ms > 16) wait_ms = 16;
        if (changed) present(renderer, texture);

        reap(); // l'app s'est arrêtée toute seule ?
        wait_step();

        // Une sauvegarde ? On relance l'app, la fenêtre reste.
        if (inotify_fd >= 0) {
            char buf[4096];
            if (read(inotify_fd, buf, sizeof buf) > 0) {
                SDL_Delay(100);
                while (read(inotify_fd, buf, sizeof buf) > 0) {}
                LOG("change detected, restarting\n");
                stop_app();
                start_app();
            }
        }
    }

    control_close();
    stop_app();
    for (int k = 0; k < waiting; k++) answer(waits[k].fifo, "dead the emulator has stopped");
    SDL_Quit();
    remove_tree(rootfs);
    if (stop_asked) answer(stop_fifo, "ok stopped");
    return 0;
}
