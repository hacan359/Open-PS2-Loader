/* RetroAchievements: talking to the PC client from the OPL menu. See src/ranet.c */
#ifndef __RANET_H__
#define __RANET_H__

/* Hashes are known; ask the PC for the watch list and store it next to
   the game. Returns 0 when the list was received, 1 when RetroAchievements
   does not know the image, -7 when the PC was still identifying it after
   the waiting rounds, another negative value when the PC did not answer
   or the transfer broke.
   info (may be NULL) receives the game title, info2 (may be NULL) the
   achievement counts as the PC reported them, e.g. info "Game Title"
   and info2 "76 achievements: 3 unlocked, 10 unsupported".
   Older PC clients report only the total, so info2 is then just
   "76 achievements". */
int raAskPC(const char *hash, const char *serial, const char *savepath,
            char *info, int infosz, char *info2, int info2sz);

/* Brings the menu network up for a launch that carries a watch list: the
   in-game driver expects the adapter to be powered already. With no
   usable network the list is dropped and the game runs untracked. A
   launch without a list is left alone. See src/ranet.c. */
void raLaunchNetworkUp(void);
int raLaunchNetPadUsable(void);

/* Sends a discovery request to the broadcast and to the RA client IP
   when it is set, and reports the outcome as two lines of text for the
   notice popup. Returns 1 when a PC client answered. */
int raNetTestLink(char *line1, int sz1, char *line2, int sz2);

/* The RA client IP from the network settings as one word, first octet
   on top; 0 when it is not set. */
u32 raNetPCAddr(void);

/* The network gamepad in the menu: a listener that starts with the
   loader and stops before a game, and the buttons it last heard. */
void raNetPadMenuStart(void);
void raNetPadMenuStop(void);
u32 raNetPadMenuButtons(void);

#endif
