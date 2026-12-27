#define _GNU_SOURCE
#include "ink.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <zlib.h>

#include "ink_model.h"

static int perfect; // --ideal

// ---------------------------------------------------------------------------
// Le travail partagé entre les cœurs : par bandes de lignes
// ---------------------------------------------------------------------------

#define BANDS 6
struct band {
    void (*work)(void *arg, int y0, int y1);
    void *arg;
    int y0, y1;
};

static void *run_band(void *data) {
    struct band *b = data;
    b->work(b->arg, b->y0, b->y1);
    return NULL;
}

static void in_bands(void (*work)(void *arg, int y0, int y1), void *arg, int y0, int y1) {
    if (y1 - y0 < 200) {
        work(arg, y0, y1);
        return;
    }
    struct band bands[BANDS];
    pthread_t threads[BANDS];
    int started[BANDS];
    for (int i = 0; i < BANDS; i++) {
        bands[i] = (struct band){work, arg, y0 + (y1 - y0) * i / BANDS, y0 + (y1 - y0) * (i + 1) / BANDS};
        started[i] = i > 0 && pthread_create(&threads[i], NULL, run_band, &bands[i]) == 0;
    }
    for (int i = 0; i < BANDS; i++) {
        if (started[i]) pthread_join(threads[i], NULL);
        else run_band(&bands[i]);
    }
}

// ---------------------------------------------------------------------------
// L'encre : où une poussée mène un point
// ---------------------------------------------------------------------------

// Un ton : par 0,15 niveau, depuis -1 (un noir ou un blanc peut être poussé un peu au-delà). Une mémoire : par 0,1.
#define TONES 120
#define FIRST_TONE -1.0f
#define TONE_STEP 0.15f
#define MEMORIES 24
#define LOWEST_MEMORY -1.02f
#define MEMORY_STEP 0.1f
#define REST 10  // la mémoire d'un point posé proprement
#define PUSH 12  // la plus longue poussée du modèle, en trames

static uint8_t next[TONES][MEMORIES][2 * PUSH + 1][2]; // [ton][mémoire][poussée + PUSH] -> ton, mémoire
static uint8_t grey_tone[16];

static int nearest(float v, float first, float step, int count) {
    int k = (int)lroundf((v - first) / step);
    return k < 0 ? 0 : k >= count ? count - 1 : k;
}

// Le modèle : le ton x et la mémoire y après une poussée de d trames.
static void learned(float x, float y, int d, float *tone, float *memory) {
    const float seen[6] = {(x - 7.5f) / 8, y, d / 8.0f, abs(d) / 8.0f, d == 0, d > 0};
    float a[48], b[48], out[2] = {NET_OUT_BIAS[0], NET_OUT_BIAS[1]};
    for (int i = 0; i < 48; i++) {
        a[i] = NET_IN_BIAS[i];
        for (int k = 0; k < 6; k++) a[i] += seen[k] * NET_IN[k][i];
        a[i] = tanhf(a[i]);
    }
    for (int i = 0; i < 48; i++) {
        b[i] = NET_MIDDLE_BIAS[i];
        for (int k = 0; k < 48; k++) b[i] += a[k] * NET_MIDDLE[k][i];
        b[i] = tanhf(b[i]);
        out[0] += b[i] * NET_OUT[i][0];
        out[1] += b[i] * NET_OUT[i][1];
    }
    *tone = x + 8 * out[0];
    *memory = 0.7f * y + out[1];
}

static void learn_tones(void *arg, int t0, int t1) {
    (void)arg;
    for (int t = t0; t < t1; t++)
        for (int m = 0; m < MEMORIES; m++)
            for (int d = -PUSH; d <= PUSH; d++) {
                float tone, memory;
                learned(FIRST_TONE + TONE_STEP * t, LOWEST_MEMORY + MEMORY_STEP * m, d, &tone, &memory);
                next[t][m][d + PUSH][0] = nearest(tone, FIRST_TONE, TONE_STEP, TONES);
                next[t][m][d + PUSH][1] = nearest(memory, LOWEST_MEMORY, MEMORY_STEP, MEMORIES);
            }
}

// Chaque point : son ton et sa mémoire (à la fin de sa dernière poussée finie), le gris demandé, et ce qu'on voit
// (0 noir à 255 blanc).
static uint8_t tones[W * H], memories[W * H], asked[W * H], shown[W * H];

// Ce qu'on voit d'un ton, sans borne : un ton au-delà du blanc ne se voit pas, mais compte tant qu'on y ajoute un écart.
static int visible(int tone) {
    return (int)((FIRST_TONE + TONE_STEP * tone) * 17 + 256.5f) - 256;
}

static uint8_t clamp255(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

// ---------------------------------------------------------------------------
// La forme d'onde
// ---------------------------------------------------------------------------

// Le fichier : pour chaque zone de température (13) et chaque mode, l'adresse de ses trames et leur taille, sur 4 octets, poids
// fort d'abord. Une trame : 256 octets, 2 bits par transition (état d'avant * 32 + état voulu) : 0 rien, 1 noir, 2 blanc.
#define WAVEFORM_SIZE (3 << 20)
#define VERSION 0x72
#define ZONES 13
#define ZONE 9 // celle de 27 à 30 °C : l'encre a été filmée à 29
#define MODES 12
#define ADDRESS(mode) (0xC0 + ZONE * 0x40 + 4 * (mode))
#define LENGTH(mode) (0x8C0 + ZONE * 0x40 + 4 * (mode))
#define FRAME 256
#define MAX_FRAMES 128
#define FRAME_MS (1000 / 75.0f)
enum { NOTHING, TO_BLACK, TO_WHITE };

int ink_waveform_fd = -1, ink_work_fd = -1;
uint16_t *ink_work;
static uint8_t *waveform;
static uint32_t first_address[MODES]; // celles du fichier : une app qui met ses propres séquences les change

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v;
}

// Combien de trames, depuis un bord (0 : le noir, 15 : le blanc), pour arriver à ce gris.
static int pushes_to(int edge, int grey) {
    int way = edge ? -1 : 1, d = 1;
    while (d < PUSH && way * (next[grey_tone[edge]][REST][PUSH + way * d][0] - grey_tone[grey]) < 0) d++;
    return edge == grey ? 0 : d;
}

// Nos séquences, quand on n'a pas celles de la liseuse : même durée, même allure. Rend la poussée de la trame f.
static int our_push(int mode, int f, int before, int after) {
    int white = after > 7, to = white ? TO_WHITE : TO_BLACK, back = white ? TO_BLACK : TO_WHITE;
    if (mode == WF_INIT) return f % 18 >= 13 || f >= 54 ? NOTHING : f / 18 == 1 ? TO_BLACK : TO_WHITE;
    if (mode == WF_DU || mode == WF_A2) { // droit au noir ou au blanc, rien d'autre
        return before == after || (after > 0 && after < 15) || f >= (mode == WF_DU ? 13 : 7) ? NOTHING : to;
    }
    int flash = mode == WF_GC16 || mode == WF_GCK16 || mode == WF_GCC16; // passe par l'autre bord
    if (!flash && before == after) return NOTHING;
    int start = mode == WF_GCC16 || mode == WF_GLRC16 ? 16 : mode == WF_GLKW16 ? 7 : 1;
    f -= start;
    if (f < 0) return NOTHING;
    if (flash) { // à l'autre bord, puis à son bord, puis on revient au gris
        int edge = 13 - pushes_to(white ? 15 : 0, after);
        if (f < 13) return back;
        return f < 13 + edge ? to : f < 26 && after > 0 && after < 15 ? back : f < 26 ? to : NOTHING;
    }
    int n = pushes_to(white ? 15 : 0, after);
    return f < 13 ? to : f >= 14 && f < 14 + n && n < 8 ? back : NOTHING;
}

static void build_ours(void) {
    static const int frames[MODES] = {67, 14, 29, 23, 23, 1, 8, 1, 29, 29, 44, 44};
    uint32_t at = 0x1000;
    for (int mode = 0; mode < MODES; mode++) {
        put32(&waveform[ADDRESS(mode)], at);
        put32(&waveform[LENGTH(mode)], frames[mode] * FRAME);
        for (int f = 0; f < frames[mode]; f++, at += FRAME)
            for (int k = 0; k < 1024 && mode != 5 && mode != 7; k++)
                waveform[at + k / 4] |= our_push(mode, f, k / 64, k % 32 / 2) << (k % 4 * 2);
    }
}

// La forme d'onde de la liseuse. 1 si elle est là et lisible.
static int read_waveform(const char *path) {
    gzFile f = path ? gzopen(path, "rb") : NULL;
    if (!f) return 0;
    int n = gzread(f, waveform, WAVEFORM_SIZE), ok = n > 0x1000 && waveform[0x50] == VERSION;
    gzclose(f);
    for (int mode = 0; mode < MODES && ok; mode++) ok = get32(&waveform[ADDRESS(mode)]) + get32(&waveform[LENGTH(mode)]) <= (uint32_t)n;
    if (!ok) memset(waveform, 0, WAVEFORM_SIZE);
    return ok;
}

static void *shared(const char *name, size_t size, int *fd) {
    *fd = memfd_create(name, MFD_CLOEXEC);
    if (*fd < 0 || ftruncate(*fd, size) < 0) return NULL;
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
    return m == MAP_FAILED ? NULL : m;
}

int ink_init(const char *path, int ideal) {
    perfect = ideal;
    in_bands(learn_tones, NULL, 0, TONES);
    for (int grey = 0; grey < 16; grey++) grey_tone[grey] = nearest(GREY_TONE[grey], FIRST_TONE, TONE_STEP, TONES);
    waveform = shared("kobo-regal_waveform", WAVEFORM_SIZE, &ink_waveform_fd);
    ink_work = shared("kobo-regal_wb", (size_t)W * H * 2, &ink_work_fd);
    if (!waveform || !ink_work) return -1;
    int real = read_waveform(path);
    if (!real) build_ours();
    for (int mode = 0; mode < MODES; mode++) first_address[mode] = get32(&waveform[ADDRESS(mode)]);
    for (int p = 0; p < W * H; p++) ink_work[p] = 30 << 11 | 30 << 6;
    memset(tones, grey_tone[15], sizeof tones);
    memset(memories, REST, sizeof memories);
    memset(asked, 15, sizeof asked);
    memset(shown, 255, sizeof shown);
    return real;
}

// ---------------------------------------------------------------------------
// Un affichage
// ---------------------------------------------------------------------------

// Une séquence est une suite de courses, chacune dans un seul sens (« 9 trames vers le blanc, puis 2 vers le noir »).
#define RUNS 12
struct ink_update {
    struct ink_rect area;
    int frames, before_ms, after_ms;
    int frame;      // la dernière trame jouée
    int own;        // les séquences de l'app, pas celles d'origine
    float left;     // la part de l'image d'avant qui reste
    int8_t runs[1024][RUNS];                 // les courses de chaque transition
    uint8_t done[MAX_FRAMES + 1][1024];      // combien sont finies après chaque trame
    int8_t current[MAX_FRAMES + 1][1024];    // et la poussée de celle en cours
    int8_t net[1024];                        // la poussée d'une séquence d'une seule course, 0 sinon
    uint16_t *way;  // la transition de chaque point ; STILL : il n'est pas poussé
    int16_t *extra; // séquences d'origine : l'écart entre le modèle et l'arrivée connue, donné peu à peu ;
                    // celles de l'app : la poussée vraiment reçue, avec les voisins, en 1/16 de trame
};
#define STILL 0xffff

static size_t work_at(int x, int y) {
    return (size_t)x * H + (H - 1 - y);
}

// Découpe les séquences de ce mode en courses.
static void cut_runs(struct ink_update *u, const uint8_t *lut) {
    for (int k = 0; k < 1024; k++) {
        int count = 0, d = 0;
        for (int f = 0; f < u->frames; f++) {
            int c = lut[f * FRAME + k / 4] >> (k % 4 * 2) & 3, way = c == TO_WHITE ? 1 : c == TO_BLACK ? -1 : 0;
            if (way && d && (way * d < 0 || abs(d) == PUSH) && count < RUNS - 1) {
                u->runs[k][count++] = d;
                d = 0;
            }
            if (abs(d + way) <= PUSH) d += way;
            u->done[f + 1][k] = count;
            u->current[f + 1][k] = d;
        }
        u->net[k] = count == 0 ? d : 0;
    }
}

// Ce que l'image d'avant laisse (mesuré à la caméra, au plus fort, en niveaux sur 15 ; A2 : pas mesuré).
static float left_by(int mode) {
    switch (mode) {
    case WF_A2: return 0.8f / 15;
    case WF_DU: return 0.4f / 15;
    case WF_GL16: return 0.3f / 15;
    case WF_GLR16: case WF_GLRC16: case WF_GLKW16: return 0.19f / 15; // REAGL
    case WF_INIT: return 0;
    default: return 0.01f;
    }
}

struct start {
    struct ink_update *u;
    const uint8_t *greys;
    int full;
};

static void start_rows(void *arg, int y0, int y1) {
    struct start *s = arg;
    struct ink_update *u = s->u;
    for (int y = y0; y < y1; y++) {
        for (int x = u->area.x; x < u->area.x + u->area.w; x++) {
            size_t i = (size_t)(y - u->area.y) * u->area.w + (x - u->area.x), p = (size_t)y * W + x;
            uint16_t *work = &ink_work[work_at(x, y)];
            int before = *work >> 11, after = 2 * s->greys[i], k = before * 32 + after;
            *work = after << 11 | before << 6;
            u->way[i] = (before == after && !s->full) || (!u->done[u->frames][k] && !u->current[u->frames][k]) ? STILL : k;
            if (u->way[i] == STILL || u->own) continue;
            // Où le modèle l'emmène, et où il arrive vraiment : à son gris, moins une trace de l'ancien.
            int t = tones[p], m = memories[p], end = u->done[u->frames][k];
            for (int r = 0; r <= end; r++) {
                int d = r < end ? u->runs[k][r] : u->current[u->frames][k];
                const uint8_t *n = next[t][m][d + PUSH];
                if (d) t = n[0], m = n[1];
            }
            int wanted = visible(grey_tone[after / 2]);
            u->extra[i] = wanted + (int)lroundf(u->left * (shown[p] - wanted)) - visible(t);
        }
    }
}

// Les poussées d'à côté comptent : un point reçoit une part de celle de ses 4 voisins au lieu de la sienne (mesuré).
static int pushed(const struct ink_update *u, int x, int y, int otherwise) {
    if (x < 0 || y < 0 || x >= u->area.w || y >= u->area.h) return otherwise;
    int k = u->way[(size_t)y * u->area.w + x];
    return k == STILL ? 0 : 16 * u->net[k];
}

static void pull_rows(void *arg, int y0, int y1) {
    struct ink_update *u = arg;
    for (int y = y0; y < y1; y++) {
        for (int x = 0; x < u->area.w; x++) {
            size_t i = (size_t)y * u->area.w + x, p = (size_t)(y + u->area.y) * W + u->area.x + x;
            int mine = pushed(u, x, y, 0);
            int gap = pushed(u, x - 1, y, mine) + pushed(u, x + 1, y, mine) + pushed(u, x, y - 1, mine) + pushed(u, x, y + 1, mine) - 4 * mine;
            int got = mine + (int)lroundf(gap / 4.0f * (gap > 0 ? PULL_WHITE : PULL_BLACK)[asked[p]]);
            u->extra[i] = got < -16 * PUSH ? -16 * PUSH : got > 16 * PUSH ? 16 * PUSH : got;
        }
    }
}

static void ask_rows(void *arg, int y0, int y1) {
    struct start *s = arg;
    for (int y = y0; y < y1; y++)
        memcpy(&asked[(size_t)y * W + s->u->area.x], &s->greys[(size_t)(y - s->u->area.y) * s->u->area.w], s->u->area.w);
}

struct ink_update *ink_start(struct ink_rect area, const uint8_t *greys, int mode, int full) {
    if (mode == WF_AUTO) mode = full ? WF_GCC16 : WF_GL16;
    if (mode == WF_GC16 && !full) mode = WF_GL16; // le driver fait pareil
    if (mode < 0 || mode >= MODES) mode = WF_GC16;
    struct ink_update *u = calloc(1, sizeof *u);
    size_t n = (size_t)area.w * area.h;
    if (!u) return NULL;
    u->way = malloc(n * sizeof *u->way), u->extra = calloc(n, sizeof *u->extra);
    uint32_t at = get32(&waveform[ADDRESS(mode)]), size = get32(&waveform[LENGTH(mode)]);
    if (!u->way || !u->extra || at > WAVEFORM_SIZE || size > WAVEFORM_SIZE - at) {
        ink_free(u);
        return NULL;
    }
    u->area = area;
    u->frames = size / FRAME < MAX_FRAMES ? size / FRAME : MAX_FRAMES;
    u->own = at != first_address[mode];
    u->left = left_by(mode);
    // Le reste du temps mesuré : le driver prépare (REAGL calcule en plus), puis coupe l'écran.
    int reagl = mode == WF_GLR16;
    u->before_ms = mode == WF_A2 ? 8 : reagl ? 190 : 50;
    u->after_ms = mode == WF_A2 ? 5 : 30;
    cut_runs(u, &waveform[at]);
    struct start s = {u, greys, full || mode == WF_INIT};
    in_bands(start_rows, &s, area.y, area.y + area.h);
    if (u->own) in_bands(pull_rows, u, 0, area.h);
    in_bands(ask_rows, &s, area.y, area.y + area.h);
    return u;
}

int ink_duration(const struct ink_update *u) {
    return perfect ? 0 : u->before_ms + (int)(u->frames * FRAME_MS) + u->after_ms;
}

struct step {
    struct ink_update *u;
    int from, to;
};

// Une séquence de l'app d'une seule course : la part déjà donnée de la poussée reçue, entre deux poussées du modèle.
static void step_pulled(struct ink_update *u, size_t i, size_t p, int f) {
    int k = u->way[i], net = k == STILL ? 0 : u->net[k];
    int got = net ? u->extra[i] * u->current[f][k] / net : u->extra[i] * f / u->frames;
    int whole = (got + 16 * PUSH) >> 4;
    if (whole > 2 * PUSH - 1) whole = 2 * PUSH - 1;
    int part = got + 16 * PUSH - 16 * whole;
    const uint8_t(*n)[2] = &next[tones[p]][memories[p]][whole];
    int tone = (n[0][0] * (16 - part) + n[1][0] * part + 8) >> 4;
    if (got) shown[p] = clamp255(visible(tone));
    if (f < u->frames || (k == STILL && !got)) return;
    tones[p] = tone;
    memories[p] = (n[0][1] * (16 - part) + n[1][1] * part + 8) >> 4;
    shown[p] = clamp255(visible(tone));
}

static void step_rows(void *arg, int y0, int y1) {
    struct step *s = arg;
    struct ink_update *u = s->u;
    int f = s->to;
    for (int y = y0; y < y1; y++) {
        size_t i = (size_t)(y - u->area.y) * u->area.w, p = (size_t)y * W + u->area.x;
        for (int x = 0; x < u->area.w; x++, i++, p++) {
            int k = u->way[i];
            if (u->own && (k == STILL || u->net[k])) {
                step_pulled(u, i, p, f);
                continue;
            }
            if (k == STILL) continue;
            for (int r = u->done[s->from][k]; r < u->done[f][k]; r++) {
                const uint8_t *n = next[tones[p]][memories[p]][u->runs[k][r] + PUSH];
                tones[p] = n[0], memories[p] = n[1];
            }
            int d = u->current[f][k];
            const uint8_t *n = next[tones[p]][memories[p]][d + PUSH];
            int tone = d ? n[0] : tones[p];
            shown[p] = clamp255(visible(tone) + (u->own ? 0 : u->extra[i] * f / u->frames));
            if (f < u->frames) continue;
            if (d) tones[p] = n[0], memories[p] = n[1];
            if (!u->own) tones[p] = nearest(shown[p] / 17.0f, FIRST_TONE, TONE_STEP, TONES), memories[p] = REST;
        }
    }
}

int ink_step(struct ink_update *u, int ms) {
    int f = perfect ? u->frames : (int)((ms - u->before_ms) / FRAME_MS);
    f = f < 0 ? 0 : f > u->frames ? u->frames : f;
    if (f <= u->frame) return 0;
    if (perfect) {
        for (int y = u->area.y; y < u->area.y + u->area.h; y++)
            for (int x = u->area.x; x < u->area.x + u->area.w; x++) shown[y * W + x] = 17 * asked[y * W + x];
    } else {
        struct step s = {u, u->frame, f};
        in_bands(step_rows, &s, u->area.y, u->area.y + u->area.h);
    }
    u->frame = f;
    return 1;
}

void ink_free(struct ink_update *u) {
    if (!u) return;
    free(u->way);
    free(u->extra);
    free(u);
}

// ---------------------------------------------------------------------------
// Les couleurs
// ---------------------------------------------------------------------------

// Mesuré sur 36 pages en couleur, photographiées sur la vraie liseuse et comparées aux valeurs envoyées, une fois retirés les
// reflets de la pièce et les réglages de la caméra : chaque composante vue (rouge, vert, bleu), en part du blanc, est un reste
// (le noir est un gris foncé) plus un mélange des valeurs des points rouges, verts et bleus : les filtres sont pâles, et la
// lumière passe de l'un à l'autre. Sur des pages que le calcul n'a pas vues, l'écart est de 10 sur 255.
#define BLACK 0.27f // là où il y avait le moins de reflets : le vrai noir est peut-être encore un peu plus foncé
static const float MIX[3][3] = {{0.367f, 0.139f, 0.224f}, {0.212f, 0.266f, 0.253f}, {0.218f, 0.104f, 0.408f}};
static const float PAPER[3] = {228, 226, 218}; // le blanc : un gris clair, un peu chaud (estimé)

struct render {
    struct ink_rect r;
    uint32_t *out;
};

// La valeur de chaque filtre autour d'un point : la moyenne de ses 3 points dans un carré de 3x3 (chaque ligne et chaque
// colonne en a un de chaque). S'y ajoute le détail du point lui-même : un trait noir reste net.
static void render_rows(void *arg, int y0, int y1) {
    struct render *s = arg;
    float black[3], mix[3][3], detail[3];
    for (int i = 0; i < 3; i++) {
        black[i] = perfect ? 0.5f : BLACK * PAPER[i] + 0.5f;
        detail[i] = 0;
        for (int k = 0; k < 3; k++) {
            mix[i][k] = perfect ? i == k : MIX[i][k] * PAPER[i] / 255;
            detail[i] += mix[i][k];
            mix[i][k] /= 3;
        }
    }
    for (int y = y0; y < y1; y++) {
        const uint8_t *rows[3] = {&shown[(size_t)(y ? y - 1 : 1) * W], &shown[(size_t)y * W], &shown[(size_t)(y < H - 1 ? y + 1 : H - 2) * W]};
        for (int x = s->r.x; x < s->r.x + s->r.w; x++) {
            int left = x ? x - 1 : 1, right = x < W - 1 ? x + 1 : W - 2, own = filter_of(x, y);
            // Le filtre du point, puis le suivant à droite, puis celui d'après : dans un carré de 3x3, trois points chacun.
            int same = rows[0][right] + rows[1][x] + rows[2][left];
            int after = rows[0][left] + rows[1][right] + rows[2][x];
            int last = rows[0][x] + rows[1][left] + rows[2][right];
            int sum[3];
            sum[own] = same, sum[(own + 1) % 3] = after, sum[(own + 2) % 3] = last;
            float fine = rows[1][x] - same / 3.0f;
            uint32_t c = 0;
            for (int i = 0; i < 3; i++) {
                float v = black[i] + mix[i][0] * sum[0] + mix[i][1] * sum[1] + mix[i][2] * sum[2] + detail[i] * fine;
                c = c << 8 | clamp255((int)v);
            }
            s->out[(size_t)y * W + x] = c;
        }
    }
}

void ink_render(struct ink_rect r, uint32_t *out) {
    int x0 = r.x > 0 ? r.x - 1 : 0, y0 = r.y > 0 ? r.y - 1 : 0;
    int x1 = r.x + r.w < W ? r.x + r.w + 1 : W, y1 = r.y + r.h < H ? r.y + r.h + 1 : H;
    struct render s = {{x0, y0, x1 - x0, y1 - y0}, out};
    in_bands(render_rows, &s, y0, y1);
}
