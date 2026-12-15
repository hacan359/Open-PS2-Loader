#ifndef _NETPAD_H_
#define _NETPAD_H_

#include <tamtypes.h>

/* The pad emulator's source for buttons that come over the network: the
   raudp module receives them from the PC and netpad reads its copy. */
int netpad_init(u8 pads, u8 options);
int netpad_attached(void);
int netpad_get_status(int port);
void netpad_reset(void);
int netpad_get_data(u8 *dst, int size, int port);
void netpad_set_rumble(u8 lrum, u8 rrum, int port);
void netpad_set_mode(int mode, int lock, int port);

#endif
