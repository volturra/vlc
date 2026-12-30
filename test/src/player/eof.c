// SPDX-License-Identifier: LGPL-2.1-or-later
/*****************************************************************************
 * eof.c: EOF player test
 *****************************************************************************
 * Copyright (C) 2018-2025 VLC authors and VideoLAN
 *****************************************************************************/

#include "common.h"

static void
test_play_pause(struct ctx *ctx)
{
    test_log("play_pause\n");

    vlc_player_t *player = ctx->player;
    vlc_player_SetPlayAndPause(player, true);

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_MS(100));
    player_set_next_mock_media(ctx, "media1", &params);
    player_start(ctx);

    /* Check the PlayAndPause if pausing at EOF */
    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);
    wait_state(ctx, VLC_PLAYER_STATE_PAUSED);

    vlc_player_SetTime(player, 0);
    vlc_player_Resume(player);

    /* Check we can resume the playback and pause again */
    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);
    wait_state(ctx, VLC_PLAYER_STATE_PAUSED);

    /* Check we stay paused */
    vlc_tick_sleep(VLC_TICK_FROM_MS(100));
    assert_state(ctx, VLC_PLAYER_STATE_PAUSED);
    test_prestop(ctx);

    vlc_player_Stop(player);

    test_end(ctx);
}

static void
test_play_pause_switch(struct ctx *ctx)
{
    test_log("play_pause_switch\n");

    vlc_player_t *player = ctx->player;
    vlc_player_SetPlayAndPause(player, true);

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_MS(100));
    player_set_next_mock_media(ctx, "media1", &params);
    player_start(ctx);

    /* Held at EOF */
    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);
    wait_state(ctx, VLC_PLAYER_STATE_PAUSED);

    /* Switch to media2, then update the next media while the held input is
     * still ending, like a playlist does when it is edited. The player must
     * still open media2, not the media that would follow it. */
    player_set_current_mock_media(ctx, "media2", &params, false);
    input_item_t *media3 = create_mock_media("media3", &params);
    assert(media3 != NULL);
    vlc_player_SetNextMedia(player, media3);

    vec_on_current_media_changed *vec = &ctx->report.on_current_media_changed;
    while (vec->size < 2)
        vlc_player_CondWait(player, &ctx->wait);
    assert(vec->data[1] == ctx->added_medias.data[1]);

    /* The switch is complete: the next media can be set again */
    vlc_player_SetNextMedia(player, media3);
    assert(vlc_player_GetNextMedia(player) == media3);

    /* media1 resumed, then media2 is held at EOF in turn */
    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);
    wait_state(ctx, VLC_PLAYER_STATE_PAUSED);

    test_prestop(ctx);
    vlc_player_Stop(player);
    test_end(ctx);

    input_item_Release(media3);
}

static void
test_switch_next(struct ctx *ctx)
{
    test_log("switch_next\n");

    vlc_player_t *player = ctx->player;

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_SEC(10));
    player_set_next_mock_media(ctx, "media1", &params);
    player_start(ctx);
    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);

    /* Switch to media2, then update the next media while media1 is still
     * stopping. The player must still open media2. */
    player_set_current_mock_media(ctx, "media2", &params, false);
    input_item_t *media3 = create_mock_media("media3", &params);
    assert(media3 != NULL);
    vlc_player_SetNextMedia(player, media3);

    vec_on_current_media_changed *vec = &ctx->report.on_current_media_changed;
    while (vec->size < 2)
        vlc_player_CondWait(player, &ctx->wait);
    assert(vec->data[1] == ctx->added_medias.data[1]);

    /* The switch is complete: the next media can be set again */
    vlc_player_SetNextMedia(player, media3);
    assert(vlc_player_GetNextMedia(player) == media3);

    test_prestop(ctx);
    vlc_player_Stop(player);
    test_end(ctx);

    input_item_Release(media3);
}

static void
test_restart_next(struct ctx *ctx)
{
    test_log("restart_next\n");

    vlc_player_t *player = ctx->player;

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_SEC(10));
    player_set_next_mock_media(ctx, "media1", &params);
    player_start(ctx);
    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);

    /* Start media1 again while it is stopping, then update the next media.
     * The player must still open media1. */
    input_item_t *media1 = ctx->added_medias.data[0];
    vlc_player_Stop(player);
    player_start(ctx);
    input_item_t *media2 = create_mock_media("media2", &params);
    assert(media2 != NULL);
    vlc_player_SetNextMedia(player, media2);
    assert(vlc_player_GetNextMedia(player) == media1);

    vec_on_current_media_changed *vec = &ctx->report.on_current_media_changed;
    while (vec->size < 2)
        vlc_player_CondWait(player, &ctx->wait);
    assert(vec->data[1] == media1);

    bool success = vlc_vector_push(&ctx->added_medias, media1);
    assert(success);
    input_item_Hold(media1);
    success = vlc_vector_push(&ctx->played_medias, media1);
    assert(success);

    test_prestop(ctx);
    vlc_player_Stop(player);
    test_end(ctx);

    input_item_Release(media2);
}

static void
test_repeat(struct ctx *ctx)
{
    test_log("repeat\n");

    vlc_player_t *player = ctx->player;
    const unsigned repeat_count = 3;
    vlc_player_SetRepeatCount(player, repeat_count);

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_MS(100));
    player_set_next_mock_media(ctx, "media1", &params);
    player_start(ctx);

    wait_state(ctx, VLC_PLAYER_STATE_PLAYING);
    wait_state(ctx, VLC_PLAYER_STATE_STOPPED);

    /* Check buffering count match the repeat count */
    assert(get_buffering_count(ctx) ==  repeat_count + 1 /* initial buffering */);

    test_end(ctx);
}

static void
test_audio_end(struct ctx *ctx, float rate)
{
    test_log("audio_end: rate %f\n", rate);

    vlc_player_t *player = ctx->player;

    struct media_params params = DEFAULT_MEDIA_PARAMS(VLC_TICK_FROM_SEC(1));
    params.track_count[VIDEO_ES] = 0;
    params.track_count[SPU_ES] = 0;
    player_set_next_mock_media(ctx, "media1", &params);
    player_set_rate(ctx, rate);
    player_start(ctx);

    wait_state(ctx, VLC_PLAYER_STATE_STOPPED);

    /* The test aout has no drain callback: EOF waits for the play date of its
     * last sample, computed by the core from two clock reads. */
    vec_on_aout_stop *vec = &ctx->report.on_aout_stop;
    assert(vec->size > 0);
    struct report_aout_stop report = VEC_LAST(vec);
    assert(report.date >= report.end_date - VLC_TICK_FROM_MS(10));

    test_end(ctx);
}

int
main(void)
{
    struct ctx ctx;
    ctx_init(&ctx, 0);
    test_play_pause(&ctx);
    test_play_pause_switch(&ctx);
    test_switch_next(&ctx);
    test_restart_next(&ctx);
    test_repeat(&ctx);
    test_audio_end(&ctx, 2.f);
    test_audio_end(&ctx, 4.f);
    ctx_destroy(&ctx);
    return 0;
}
