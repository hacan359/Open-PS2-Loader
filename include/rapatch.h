/* RetroAchievements: picking a game's patches on the TV. See src/rapatch.c */
#ifndef __RAPATCH_H__
#define __RAPATCH_H__

/* I/O thread, after the image was hashed: asks the PC which kinds of
   patch it has for the game and hands them to the menu thread. path is
   the game's device, crc the checksum of its executable. */
void raPatchesOffer(const char *path, const char *startup, const char *hash, unsigned int crc);

/* The kinds of patch the list stored for a game carries; 0 without a
   list. Reads the list into memory. */
unsigned int raPatchesStored(const char *path, const char *startup);

/* Menu thread, every frame: shows the list once an offer is ready and
   sends the choice to the PC. */
void raPatchesPoll(void);

#endif
