#define _GNU_SOURCE
#include "devopen.h"
#include "../seat/seat_client.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static int g_seat;

int gui_seat_connect(void)
{
    if (!g_seat && seat_client_connect() == 0) g_seat = 1;
    return g_seat;
}
int gui_seat_enabled(void) { return g_seat; }

int gui_dev_open(const char *path, int flags, int *id)
{
    if (id) *id = -1;
    if (g_seat) {
        int sid = -1, fd = seat_client_open(path, &sid);
        if (fd < 0) { errno = EACCES; return -1; }
        if (id) *id = sid;
        return fd;
    }
    return open(path, flags | O_CLOEXEC);
}

void gui_dev_close(int fd, int id)
{
    if (fd >= 0) close(fd);
    if (g_seat && id >= 0) seat_client_close_device(id);
}
