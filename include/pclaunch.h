/* RA: a game started from the xeRAbora client on the PC. See src/pclaunch.c */
#ifndef __PCLAUNCH_H__
#define __PCLAUNCH_H__

/* Called once per menu frame: starts a game the PC requested, if one
   is pending. Does not return when the game boots. */
void raPcLaunchPoll(void);

#endif
