#define _GNU_SOURCE
#include "speed.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Le noyau sait limiter un groupe de fils (cgroup v2, cpu.max) : tant de microsecondes de calcul par période. La Kobo a 2
// cœurs, chacun N fois plus lent que ceux du PC : chaque fil a son groupe, qui calcule 1/N du temps, et tous ensemble 2/N.
//   scope/emu        l'émulateur, à pleine vitesse
//   scope/app        les programmes ralentis : 2/N
//   scope/app/t-TID  un fil : 1/N
#define CORES 2
#define QUOTA_US 1000 // le plus petit que le noyau accepte
#define EVERY_US 5000 // on cherche les nouveaux fils à ce rythme

static char scope[PATH_MAX]; // "" : pas de limites
static double times;

static int put(const char *path, const char *format, ...) {
    char text[64];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    int ok = fd >= 0 && write(fd, text, n) == n;
    if (fd >= 0) close(fd);
    return ok ? 0 : -1;
}

static int get(const char *path, char *text, size_t size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, text, size - 1);
    if (fd >= 0) close(fd);
    text[n > 0 ? n : 0] = 0;
    return n < 0 ? -1 : 0;
}

// Un calcul comme en font les apps (tramer un écran) : 28 ms sur la Libra Colour à 2 GHz. Elle est, elle, de 7 fois (PNG,
// compression) à 19 fois (copies d'écrans entiers) plus lente qu'un PC selon le calcul ; celui-ci la montre trop rapide : sur
// onze calculs (JPEG, JSON, tri… et trois étapes d'un affichage de kobo-os, mesurées sur la liseuse), il faut 1,57 fois plus.
#define KOBO_MS (28 * 1.57)
#define WIDTH 1264
#define HEIGHT 1680
static double work_ms(void) {
    static uint8_t in[WIDTH * HEIGHT];
    static uint32_t out[WIDTH * HEIGHT];
    static int error[WIDTH + 2];
    struct timespec a, b;
    for (int i = 0; i < WIDTH * HEIGHT; i++) in[i] = i * 7 >> 3;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int y = 0; y < HEIGHT; y++) {
        int carry = 0;
        for (int x = 0; x < WIDTH; x++) {
            int v = in[y * WIDTH + x] + carry + error[x + 1], shown = v > 127 ? 255 : 0, left = v - shown;
            carry = left * 7 / 16;
            error[x] += left * 3 / 16;
            error[x + 1] = left * 5 / 16;
            out[y * WIDTH + x] = shown * 0x10101u;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    __asm__ volatile("" : : "r"(out) : "memory"); // le résultat compte
    return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
}

// Demande à systemd un groupe à nous (scope), où il nous laisse faire. 0 si on y est.
static int own_scope(void) {
    char name[64], pid[32], dir[64], text[PATH_MAX];
    snprintf(name, sizeof name, "kobo-emu-%d.scope", getpid());
    snprintf(pid, sizeof pid, "%d", getpid());
    snprintf(dir, sizeof dir, "/run/user/%d", getuid()); // un essai peut avoir changé XDG_RUNTIME_DIR
    pid_t child = fork();
    if (child == 0) {
        int null = open("/dev/null", O_RDWR);
        dup2(null, 0), dup2(null, 1), dup2(null, 2);
        setenv("XDG_RUNTIME_DIR", dir, 1);
        execlp("busctl", "busctl", "--user", "call", "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
               "org.freedesktop.systemd1.Manager", "StartTransientUnit", "ssa(sv)a(sa(sv))", name, "fail", "2",
               "PIDs", "au", "1", pid, "Delegate", "b", "true", "0", (char *)NULL);
        _exit(127);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) < 0 || status != 0) return -1;
    for (int i = 0; i < 100; i++) {
        if (get("/proc/self/cgroup", text, sizeof text) == 0 && !strncmp(text, "0::/", 4) && strstr(text, name)) {
            text[strcspn(text, "\n")] = 0;
            snprintf(scope, sizeof scope, "/sys/fs/cgroup%.3000s", text + 3);
            return 0;
        }
        usleep(10000);
    }
    return -1;
}

static char *in_scope(char *path, size_t size, const char *name) {
    snprintf(path, size, "%s/%s", scope, name);
    return path;
}

// Le groupe d'un fil : 1/N du temps.
static void limit_thread(int tid) {
    char dir[64], path[PATH_MAX + 128];
    snprintf(dir, sizeof dir, "app/t-%d", tid);
    if (mkdir(in_scope(path, sizeof path, dir), 0755) < 0) return;
    snprintf(dir, sizeof dir, "app/t-%d/cgroup.type", tid);
    put(in_scope(path, sizeof path, dir), "threaded");
    snprintf(dir, sizeof dir, "app/t-%d/cpu.max", tid);
    put(in_scope(path, sizeof path, dir), "%d %d", QUOTA_US, (int)(QUOTA_US * times));
    snprintf(dir, sizeof dir, "app/t-%d/cgroup.threads", tid);
    put(in_scope(path, sizeof path, dir), "%d", tid);
}

// Les fils rangés dans ce groupe : chacun aura le sien, sauf owner, qui y est chez lui. Rend le nombre de fils trouvés.
static int spread(const char *group, int owner) {
    char dir[NAME_MAX + 64], path[PATH_MAX + NAME_MAX + 128];
    static char text[65536];
    snprintf(dir, sizeof dir, "%s/cgroup.threads", group);
    if (get(in_scope(path, sizeof path, dir), text, sizeof text) < 0) return 0;
    int found = 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        found++;
        if (atoi(line) != owner) limit_thread(atoi(line));
    }
    return found;
}

// Un nouveau fil, ou un nouveau programme, naît dans le groupe de celui qui l'a créé : on lui donne le sien. Les groupes vides
// sont retirés.
static void *follow_threads(void *arg) {
    char path[PATH_MAX + NAME_MAX + 128];
    for (;; usleep(EVERY_US)) {
        spread("app", 0);
        DIR *d = opendir(in_scope(path, sizeof path, "app"));
        struct dirent *entry;
        while (d && (entry = readdir(d))) {
            int tid;
            char group[NAME_MAX + 16];
            if (sscanf(entry->d_name, "t-%d", &tid) != 1 || tid == 0) continue; // t-0 : vide, il garde app/ en « threaded »
            snprintf(group, sizeof group, "app/%s", entry->d_name);
            if (spread(group, tid) == 0) rmdir(in_scope(path, sizeof path, group));
        }
        if (d) closedir(d);
    }
    return arg;
}

double speed_init(void) {
    double best = 1e9;
    for (int i = 0; i < 8; i++) {
        double ms = work_ms();
        best = ms < best ? ms : best;
    }
    times = KOBO_MS / best;
    if (times <= 1) return times;
    char path[PATH_MAX + 128];
    if (own_scope() < 0) return 0;
    if (mkdir(in_scope(path, sizeof path, "emu"), 0755) < 0 || mkdir(in_scope(path, sizeof path, "app"), 0755) < 0 ||
        put(in_scope(path, sizeof path, "emu/cgroup.procs"), "%d", getpid()) < 0 ||
        put(in_scope(path, sizeof path, "cgroup.subtree_control"), "+cpu") < 0 ||
        put(in_scope(path, sizeof path, "app/cpu.max"), "%d %d", CORES * QUOTA_US, (int)(QUOTA_US * times)) < 0 ||
        mkdir(in_scope(path, sizeof path, "app/t-0"), 0755) < 0 ||
        put(in_scope(path, sizeof path, "app/t-0/cgroup.type"), "threaded") < 0 ||
        put(in_scope(path, sizeof path, "app/cgroup.subtree_control"), "+cpu") < 0) {
        scope[0] = 0;
        return 0;
    }
    setenv("KOBO_EMU_SCOPE", scope, 1);
    pthread_t thread;
    if (pthread_create(&thread, NULL, follow_threads, NULL) == 0) pthread_detach(thread);
    return times;
}

void speed_slow(pid_t pid) {
    char path[PATH_MAX + 128];
    if (!scope[0]) return;
    snprintf(path, sizeof path, "/proc/%d/cgroup", pid);
    char text[PATH_MAX];
    if (get(path, text, sizeof text) == 0 && strstr(text, "/app/")) return; // déjà
    put(in_scope(path, sizeof path, "app/cgroup.procs"), "%d", pid);
}

long speed_used(void) {
    char path[PATH_MAX + 128], text[1024];
    long long us;
    if (!scope[0] || get(in_scope(path, sizeof path, "app/cpu.stat"), text, sizeof text) < 0 ||
        sscanf(text, "usage_usec %lld", &us) != 1) return -1;
    return us == 0 ? -1 : (long)(us * times / 1000);
}

void speed_leave(void) {
    const char *ours = getenv("KOBO_EMU_SCOPE");
    char path[PATH_MAX + 128];
    if (!ours) return;
    snprintf(path, sizeof path, "%s/emu/cgroup.procs", ours);
    put(path, "%d", getpid());
}
