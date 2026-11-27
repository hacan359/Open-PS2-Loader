#include "pademu.h"
#include "netpad.h"

#define NETPAD_PORTS 4

/* pademu's PAD_STATE_RUNNING. */
#define NETPAD_STATE_RUNNING 0x08

/* raudp's export 5: copies the last state from the PC; 2 while it is
   fresh, 1 while the PC is quiet but its pad still counts as plugged in,
   0 when there is none. */
#define NETPAD_RAUDP_VERSION 0x0100
#define NETPAD_RAUDP_EXPORT  5
#define NETPAD_REPORT_LEN    18

/* Pad polls answered as "no pad" when the PC's pad appears, so the game
   sets it up the way it does a pad that was just plugged in. */
#define NETPAD_PLUG_POLLS 60

/* Calls between two searches for raudp while it is not loaded. */
#define NETPAD_FIND_EVERY 64

typedef int (*netpad_read_t)(u8 *dst, int size);

static netpad_read_t netpad_read = NULL;
static u8 netpad_find_wait = 0;
static u8 netpad_enabled = 0;
static u8 netpad_on = 0;
static u8 netpad_plug[NETPAD_PORTS];
static u8 netpad_analog[NETPAD_PORTS];

/* Finds raudp's export once it is loaded; NULL until then. */
static netpad_read_t netpad_find(void)
{
    void *exp;

    if (netpad_read != NULL)
        return netpad_read;

    if (netpad_find_wait > 0) {
        netpad_find_wait--;
        return NULL;
    }
    netpad_find_wait = NETPAD_FIND_EVERY;

    exp = GetExportTable("raudp", NETPAD_RAUDP_VERSION);
    if (exp != NULL)
        netpad_read = (netpad_read_t)GetExportEntry(exp, NETPAD_RAUDP_EXPORT);

    return netpad_read;
}

/* Fills rep with the PC's state, or a neutral pad when it is not fresh.
   Returns raudp's answer, 0 without raudp. */
static int netpad_state(u8 *rep)
{
    netpad_read_t read = netpad_find();

    if (read != NULL)
        return read(rep, NETPAD_REPORT_LEN);

    mips_memset(&rep[0], 0xFF, 2);
    mips_memset(&rep[2], 0x80, 4);
    mips_memset(&rep[6], 0x00, NETPAD_REPORT_LEN - 6);

    return 0;
}

int netpad_init(u8 pads, u8 options)
{
    (void)options;

    netpad_enabled = pads;

    return 1;
}

/* Says whether a PC drives the pad now. When one appears, every port
   starts over as a pad that was just plugged in. */
int netpad_attached(void)
{
    u8 rep[NETPAD_REPORT_LEN];
    u8 on = netpad_state(rep) > 0;
    int i;

    if (on && !netpad_on) {
        for (i = 0; i < NETPAD_PORTS; i++) {
            netpad_analog[i] = 0;
            netpad_plug[i] = NETPAD_PLUG_POLLS;
        }
    }
    netpad_on = on;

    return on;
}

int netpad_get_status(int port)
{
    if (!((netpad_enabled >> port) & 1))
        return 0;

    if (netpad_plug[port] > 0) {
        netpad_plug[port]--;
        return 0;
    }

    return NETPAD_STATE_RUNNING;
}

void netpad_reset(void)
{
}

/* Every enabled port gets the same state. */
int netpad_get_data(u8 *dst, int size, int port)
{
    u8 rep[NETPAD_REPORT_LEN];

    netpad_state(rep);

    if (size > NETPAD_REPORT_LEN)
        size = NETPAD_REPORT_LEN;
    mips_memcpy(dst, rep, size);

    return netpad_analog[port] & 1;
}

/* TODO: send the motors' state back to the PC. */
void netpad_set_rumble(u8 lrum, u8 rrum, int port)
{
    (void)lrum;
    (void)rrum;
    (void)port;
}

void netpad_set_mode(int mode, int lock, int port)
{
    netpad_analog[port] = lock == 3 ? 3 : mode;
}
