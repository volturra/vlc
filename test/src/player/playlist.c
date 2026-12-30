// SPDX-License-Identifier: LGPL-2.1-or-later
/*****************************************************************************
 * playlist.c: tests of a playlist edited while its player stops or switches
 *****************************************************************************
 * Copyright (C) 2026 VLC authors and VideoLAN
 *****************************************************************************/

#include "common.h"

#include <vlc_playlist.h>

struct pl_ctx
{
    vlc_playlist_t *playlist;
    vlc_player_t *player;
    vlc_player_listener_id *listener;
    vlc_cond_t wait;
    input_item_t *media[4];
    unsigned media_changed;
};

static void
on_state_changed(vlc_player_t *player, enum vlc_player_state state, void *data)
{
    (void) player; (void) state;
    struct pl_ctx *pl = data;
    vlc_cond_signal(&pl->wait);
}

static void
on_current_media_changed(vlc_player_t *player, input_item_t *media, void *data)
{
    (void) player; (void) media;
    struct pl_ctx *pl = data;
    pl->media_changed++;
    vlc_cond_signal(&pl->wait);
}

static void
pl_wait_state(struct pl_ctx *pl, enum vlc_player_state state)
{
    while (vlc_player_GetState(pl->player) != state)
        vlc_player_CondWait(pl->player, &pl->wait);
}

/* Plays the first of 3 items, and returns with the playlist locked */
static void
pl_init(struct pl_ctx *pl, struct ctx *ctx)
{
    pl->playlist = vlc_playlist_New(VLC_OBJECT(ctx->vlc->p_libvlc_int),
                                    VLC_PLAYLIST_PREPARSING_DISABLED, 0, 0);
    assert(pl->playlist != NULL);
    pl->player = vlc_playlist_GetPlayer(pl->playlist);
    vlc_cond_init(&pl->wait);
    pl->media_changed = 0;

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_SEC(10));
    static const char *const names[] = { "media1", "media2", "media3", "media4" };
    for (size_t i = 0; i < ARRAY_SIZE(names); ++i)
    {
        pl->media[i] = create_mock_media(names[i], &params);
        assert(pl->media[i] != NULL);
    }

    static const struct vlc_player_cbs cbs = {
        .on_state_changed = on_state_changed,
        .on_current_media_changed = on_current_media_changed,
    };
    vlc_playlist_Lock(pl->playlist);
    pl->listener = vlc_player_AddListener(pl->player, &cbs, pl);
    assert(pl->listener != NULL);

    int ret = vlc_playlist_Append(pl->playlist, pl->media, 3);
    assert(ret == VLC_SUCCESS);
    ret = vlc_playlist_PlayAt(pl->playlist, 0);
    assert(ret == VLC_SUCCESS);
    pl_wait_state(pl, VLC_PLAYER_STATE_PLAYING);
}

static void
pl_destroy(struct pl_ctx *pl)
{
    vlc_player_RemoveListener(pl->player, pl->listener);
    vlc_playlist_Unlock(pl->playlist);
    vlc_playlist_Delete(pl->playlist);
    for (size_t i = 0; i < ARRAY_SIZE(pl->media); ++i)
        input_item_Release(pl->media[i]);
}

static void
pl_assert_current(struct pl_ctx *pl, size_t media, ssize_t index)
{
    assert(vlc_player_GetCurrentMedia(pl->player) == pl->media[media]);
    assert(vlc_playlist_GetCurrentIndex(pl->playlist) == index);
}

/* An edit while the player stops does not change the current item */
static void
test_stop_edit(struct ctx *ctx, bool restart)
{
    test_log("stop_edit (restart: %d)\n", restart);
    struct pl_ctx pl;
    pl_init(&pl, ctx);

    vlc_playlist_Stop(pl.playlist);
    int ret = vlc_playlist_AppendOne(pl.playlist, pl.media[3]);
    assert(ret == VLC_SUCCESS);

    if (!restart)
    {
        pl_wait_state(&pl, VLC_PLAYER_STATE_STOPPED);
        pl_assert_current(&pl, 0, 0);
    }
    ret = vlc_playlist_Start(pl.playlist);
    assert(ret == VLC_SUCCESS);
    if (restart)
        while (pl.media_changed < 2)
            vlc_player_CondWait(pl.player, &pl.wait);
    pl_wait_state(&pl, VLC_PLAYER_STATE_PLAYING);
    pl_assert_current(&pl, 0, 0);
    assert(vlc_player_GetNextMedia(pl.player) == pl.media[1]);

    pl_destroy(&pl);
}

/* An item started again after a stop is still followed by the next one */
static void
test_stop_start(struct ctx *ctx)
{
    test_log("stop_start\n");
    struct pl_ctx pl;
    pl_init(&pl, ctx);

    vlc_playlist_Stop(pl.playlist);
    pl_wait_state(&pl, VLC_PLAYER_STATE_STOPPED);
    int ret = vlc_playlist_Start(pl.playlist);
    assert(ret == VLC_SUCCESS);
    pl_wait_state(&pl, VLC_PLAYER_STATE_PLAYING);
    pl_assert_current(&pl, 0, 0);
    assert(vlc_player_GetNextMedia(pl.player) == pl.media[1]);

    pl_destroy(&pl);
}

/* A stop while the player switches to an item: it is opened, but not played */
static void
test_switch_stop(struct ctx *ctx, bool edit, bool restart)
{
    test_log("switch_stop (edit: %d, restart: %d)\n", edit, restart);
    struct pl_ctx pl;
    pl_init(&pl, ctx);

    int ret = vlc_playlist_GoTo(pl.playlist, 1);
    assert(ret == VLC_SUCCESS);
    vlc_playlist_Stop(pl.playlist);
    if (edit)
    {
        ret = vlc_playlist_AppendOne(pl.playlist, pl.media[3]);
        assert(ret == VLC_SUCCESS);
    }
    if (restart)
    {
        ret = vlc_playlist_Start(pl.playlist);
        assert(ret == VLC_SUCCESS);
    }

    while (pl.media_changed < 2)
        vlc_player_CondWait(pl.player, &pl.wait);
    pl_assert_current(&pl, 1, 1);
    if (!restart)
    {
        pl_wait_state(&pl, VLC_PLAYER_STATE_STOPPED);
        assert(!vlc_player_IsStarted(pl.player));
        ret = vlc_playlist_Start(pl.playlist);
        assert(ret == VLC_SUCCESS);
    }
    pl_wait_state(&pl, VLC_PLAYER_STATE_PLAYING);
    pl_assert_current(&pl, 1, 1);
    assert(vlc_player_GetNextMedia(pl.player) == pl.media[2]);

    pl_destroy(&pl);
}

/* The item that the player switches to is removed */
static void
test_switch_remove(struct ctx *ctx)
{
    test_log("switch_remove\n");
    struct pl_ctx pl;
    pl_init(&pl, ctx);

    int ret = vlc_playlist_GoTo(pl.playlist, 1);
    assert(ret == VLC_SUCCESS);
    assert(vlc_player_GetNextMedia(pl.player) == pl.media[1]);
    vlc_playlist_RemoveOne(pl.playlist, 1);

    while (pl.media_changed < 2)
        vlc_player_CondWait(pl.player, &pl.wait);
    pl_assert_current(&pl, 2, 1);

    pl_destroy(&pl);
}

enum clear_edit
{
    CLEAR_EDIT_NONE,
    CLEAR_EDIT_APPEND,
    CLEAR_EDIT_APPEND_REMOVE,
};

/* The playlist is cleared and started again while the player stops: the new
 * item is played, never the one that was cleared */
static void
test_clear_start(struct ctx *ctx, bool stop, enum clear_edit edit, bool start)
{
    test_log("clear_start (stop: %d, edit: %d, start: %d)\n", stop, edit, start);
    struct pl_ctx pl;
    pl_init(&pl, ctx);

    if (stop)
        vlc_playlist_Stop(pl.playlist);
    vlc_playlist_Clear(pl.playlist);
    if (edit != CLEAR_EDIT_NONE)
    {
        int ret = vlc_playlist_AppendOne(pl.playlist, pl.media[3]);
        assert(ret == VLC_SUCCESS);
    }
    if (start)
    {
        int ret = vlc_playlist_Start(pl.playlist);
        assert((ret == VLC_SUCCESS) == (edit != CLEAR_EDIT_NONE));
    }
    if (edit == CLEAR_EDIT_APPEND_REMOVE)
        vlc_playlist_RemoveOne(pl.playlist, 0);

    while (pl.media_changed < 2)
        vlc_player_CondWait(pl.player, &pl.wait);
    if (start && edit == CLEAR_EDIT_APPEND)
    {
        pl_assert_current(&pl, 3, 0);
        pl_wait_state(&pl, VLC_PLAYER_STATE_PLAYING);
        pl_assert_current(&pl, 3, 0);
    }
    else
    {
        pl_wait_state(&pl, VLC_PLAYER_STATE_STOPPED);
        assert(vlc_player_GetCurrentMedia(pl.player) == NULL);
        assert(vlc_playlist_GetCurrentIndex(pl.playlist) == -1);
        assert(!vlc_player_IsStarted(pl.player));
    }

    pl_destroy(&pl);
}

int
main(void)
{
    struct ctx ctx;
    ctx_init(&ctx, 0);
    /* Not the player of the playlist, but the test audio output locks it */
    vlc_player_Unlock(ctx.player);
    test_stop_edit(&ctx, true);
    test_stop_edit(&ctx, false);
    test_switch_remove(&ctx);
    for (int i = 0; i < 4; ++i)
        test_switch_stop(&ctx, i & 1, i & 2);
    test_stop_start(&ctx);
    for (int stop = 0; stop < 2; ++stop)
    {
        test_clear_start(&ctx, stop, CLEAR_EDIT_NONE, true);
        test_clear_start(&ctx, stop, CLEAR_EDIT_APPEND, true);
        test_clear_start(&ctx, stop, CLEAR_EDIT_APPEND, false);
        test_clear_start(&ctx, stop, CLEAR_EDIT_APPEND_REMOVE, true);
    }
    vlc_player_Lock(ctx.player);
    ctx_destroy(&ctx);
    return 0;
}
