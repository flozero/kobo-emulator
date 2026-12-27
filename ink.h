// L'écran d'encre : chaque point suivi, trame par trame, comme sur la liseuse.
//
// Le driver ne sait faire qu'une chose : à chaque trame (75 par seconde), pousser chaque point vers le noir, vers le blanc, ou
// le laisser. Quelle poussée, à quelle trame : c'est la forme d'onde, une table [mode][trame][état d'avant][état voulu].
// Avec celle d'une vraie liseuse (rootfs/data/init_bin/wf_lut.gz), ce sont ses séquences ; sinon, des séquences à nous, de la
// même durée. Ce que devient un point poussé : le modèle appris à la caméra (ink_model.h).
#pragma once
#include <stdint.h>

#define W 1264
#define H 1680

struct ink_rect {
    int x, y, w, h;
};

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

// Les deux mémoires du driver qu'une app peut ouvrir (memfd) : la forme d'onde (/dev/regal_waveform) et le tampon de travail
// (/dev/regal_wb) : 16 bits par point, l'écran couché (une ligne par x, de bas en haut). Bits 11 à 15 : l'état voulu par la
// dernière demande (0 à 31 : le gris fois deux) ; 6 à 10 : celui d'avant.
extern int ink_waveform_fd, ink_work_fd;
extern uint16_t *ink_work;

// Prépare tout, l'écran blanc. waveform : le fichier de la forme d'onde, s'il existe. ideal : un écran parfait.
// -1 si la mémoire manque, 1 avec la vraie forme d'onde, 0 avec la nôtre.
int ink_init(const char *waveform, int ideal);

// Un affichage : le gris voulu de chaque point (0 à 15, rangés comme area), le mode, et si même les points qui ne changent pas
// sont poussés. A libérer avec ink_free.
struct ink_update;
struct ink_update *ink_start(struct ink_rect area, const uint8_t *greys, int mode, int full);
int ink_duration(const struct ink_update *u); // en ms
// Où en est l'encre, ms après le début. 1 si elle a bougé.
int ink_step(struct ink_update *u, int ms);
void ink_free(struct ink_update *u);

// Les couleurs que l'œil voit dans cette zone (et un point autour), dans out (W par ligne, 0xRRGGBB).
void ink_render(struct ink_rect r, uint32_t *out);

// Devant chaque point, un filtre rouge (0), vert (1) ou bleu (2), en diagonales (mesuré).
static inline int filter_of(int x, int y) {
    return (x + y + 1) % 3;
}
