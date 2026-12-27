// La vitesse de la liseuse : les programmes de l'app n'ont que la part du processeur que la Kobo leur donnerait.
#pragma once
#include <sys/types.h>

// Prépare les limites. Rend combien de fois ce PC est plus rapide que la Kobo, 0 si on ne peut pas ralentir
// (il faut systemd et les cgroups v2). A appeler avant de lancer l'app.
double speed_init(void);

// Ce programme, et tous ceux qu'il lancera, vont à la vitesse de la liseuse.
void speed_slow(pid_t pid);

// Le temps de calcul pris par les programmes ralentis, en ms de liseuse. -1 si aucun ne l'est.
long speed_used(void);

// Ce programme-ci n'est pas ralenti (la sortie audio, lancée par l'app).
void speed_leave(void);
