// SPDX-License-Identifier: LGPL-2.1-or-later
/*****************************************************************************
 * respawn.c: test requests queued while the preparser process cannot restart
 *****************************************************************************
 * Copyright (C) 2026 VLC authors and VideoLAN
 *****************************************************************************/

#include "../../libvlc/test.h"
#include "../lib/libvlc_internal.h"

#include <vlc_common.h>
#include <vlc_preparser.h>
#include <vlc_input_item.h>

#if defined(HAVE_VLC_EXTERNAL_PREPARSER) && !defined(_WIN32)
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

struct request
{
    struct vlc_preparser_req *req;
    input_item_t *item;
    vlc_sem_t ended;
    int status;
};

static void on_ended(struct vlc_preparser_req *req, int status, void *userdata)
{
    (void) req;
    struct request *r = userdata;
    r->status = status;
    vlc_sem_post(&r->ended);
}

static void submit(vlc_preparser_t *preparser, struct request *r,
                   const char *mrl)
{
    static const struct vlc_preparser_cbs cbs = { .on_ended = on_ended };

    r->item = input_item_New(mrl, "item");
    assert(r->item != NULL);
    vlc_sem_init(&r->ended, 0);
    r->req = vlc_preparser_req_NewParse(preparser, r->item,
                                        VLC_PREPARSER_TYPE_PARSE, &cbs, r);
    assert(r->req != NULL);
    int ret = vlc_preparser_Submit(preparser, r->req);
    assert(ret == VLC_SUCCESS);
}

static int wait_end(struct request *r)
{
    vlc_sem_wait(&r->ended);
    vlc_preparser_req_Release(r->req);
    input_item_Release(r->item);
    return r->status;
}

int main(void)
{
    test_init();

    static const char *const argv[] = { "-v", "--ignore-config" };
    libvlc_instance_t *vlc = libvlc_new(ARRAY_SIZE(argv), argv);
    assert(vlc != NULL);

    const struct vlc_preparser_cfg cfg = {
        .types = VLC_PREPARSER_TYPE_PARSE,
        .max_parser_threads = 1,
        .timeout = VLC_TICK_INVALID,
        .external_process = true,
    };
    vlc_preparser_t *preparser =
        vlc_preparser_New(VLC_OBJECT(vlc->p_libvlc_int), &cfg);
    assert(preparser != NULL);

    char dir[] = "/tmp/vlc-respawn-XXXXXX";
    char *ptr = mkdtemp(dir);
    assert(ptr != NULL);
    char *fifo, *fifo_mrl;
    int ret = asprintf(&fifo, "%s/fifo", dir);
    assert(ret > 0);
    ret = asprintf(&fifo_mrl, "file://%s", fifo);
    assert(ret > 0);
    ret = mkfifo(fifo, 0600);
    assert(ret == 0);
    /* Also open for reading, so that it neither blocks nor ends */
    int fd = open(fifo, O_RDWR | O_CLOEXEC);
    assert(fd >= 0);
    ssize_t written = write(fd, "x", 1);
    assert(written == 1);

    /* The process is running: the next one will not be found */
    char *lib_path = strdup(getenv("VLC_LIB_PATH"));
    assert(lib_path != NULL);
    setenv("VLC_LIB_PATH", "/nonexistent/modules", 1);

    static const char mock[] = "mock://length=1000000;audio_track_count=1";
    struct request blocked, queued, next;
    submit(preparser, &blocked, fifo_mrl);
    submit(preparser, &queued, mock);

    /* Once the process has read the FIFO, it waits there for more data */
    int unread;
    do
    {
        vlc_tick_sleep(VLC_TICK_FROM_MS(20));
        ret = ioctl(fd, FIONREAD, &unread);
        assert(ret == 0);
    } while (unread > 0);

    /* The process is stopped with the canceled request, and is not restarted:
     * the queued request still ends */
    size_t count = vlc_preparser_Cancel(preparser, blocked.req);
    assert(count == 1);
    ret = wait_end(&blocked);
    assert(ret == -EINTR);
    ret = wait_end(&queued);
    assert(ret != VLC_SUCCESS);

    /* The next request starts a new process */
    setenv("VLC_LIB_PATH", lib_path, 1);
    submit(preparser, &next, mock);
    ret = wait_end(&next);
    assert(ret == VLC_SUCCESS);

    vlc_preparser_Delete(preparser);
    libvlc_release(vlc);

    close(fd);
    unlink(fifo);
    rmdir(dir);
    free(lib_path);
    free(fifo_mrl);
    free(fifo);
    return 0;
}
#else
int main(void)
{
    return 77;
}
#endif
