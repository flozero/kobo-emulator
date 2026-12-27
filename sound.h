// La sortie audio : lancé sous le nom gst-launch-1.0, l'émulateur joue le rôle de celui de la Kobo.
#pragma once

// Joue l'entrée (s16le ; sample-rate= et num-channels= dans argv) sur le PC, avec le retard d'un casque Bluetooth. Muet, à la
// même vitesse, avec KOBO_EMU_MUTE ou sans carte son. Finit avec l'entrée, ou quand le casque part. Rend le code de sortie.
int sound_play(int argc, char **argv);
