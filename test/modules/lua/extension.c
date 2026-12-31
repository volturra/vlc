/*****************************************************************************
 * extension.c: test for the lua extension module
 *****************************************************************************
 * Copyright (C) 2023 Videolabs
 *
 * Authors: Alexandre Janniaux <ajanni@videolabs.io>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 2.1 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston MA 02110-1301, USA.
 *****************************************************************************/

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

/* Define a builtin module for mocked parts */
#define MODULE_NAME test_lua_extension
#undef VLC_DYNAMIC_PLUGIN

#include "../../libvlc/test.h"

#include <vlc/vlc.h>

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_modules.h>
#include <vlc_interface.h>
#include <vlc_playlist.h>
#include <vlc_player.h>
#include <vlc_extensions.h>
#include <vlc_input_item.h>
#include <vlc_dialog.h>

#include <limits.h>

#include "../lib/libvlc_internal.h"

const char vlc_module_name[] = MODULE_STRING;

static int exitcode = 0;

static int OnLuaEventTriggered(vlc_object_t *obj, const char *name,
        vlc_value_t oldv, vlc_value_t newv, void *opaque)
{
    (void)obj; (void)name; (void)oldv; (void)newv;
    vlc_sem_t *sem = opaque;
    vlc_sem_post(sem);
    return VLC_SUCCESS;
}

/* Checks that the extension from the test is correctly probed. The extensions
 * of an installed VLC or of the build tree are probed too, so look for the one
 * loaded from the test directory. */
static extension_t *FindTestExtension(extensions_manager_t *mgr)
{
    static const char test_dir[] = TOP_SRCDIR "/test/modules/";
    extension_t *ext = NULL;
    ARRAY_FOREACH(ext, mgr->extensions)
    {
        if (strncmp(ext->psz_name, test_dir, sizeof (test_dir) - 1) == 0)
            break;
        ext = NULL;
    }
    assert(ext != NULL);
    return ext;
}

/* Unsets the media and waits until the listeners are notified */
static void ClearMedia(vlc_player_t *player)
{
    vlc_player_Lock(player);
    vlc_player_SetCurrentMedia(player, NULL);
    while (vlc_player_GetCurrentMedia(player) != NULL)
    {
        vlc_player_Unlock(player);
        vlc_tick_sleep(VLC_TICK_FROM_MS(50));
        vlc_player_Lock(player);
    }
    vlc_player_Unlock(player);
}

/* Closes an extension whose script blocks while it is loaded */
static void TestBlockedLoad(extensions_manager_t *mgr, vlc_sem_t *sem_load,
                            bool deactivate)
{
    vlc_player_t *player = mgr->player;
    input_item_t *item = input_item_New("mock://length=100000000000000000",
                                        "lua_test_blocked");
    assert(item != NULL);

    mgr->p_module = module_need(mgr, "extension", "lua", true);
    assert(mgr->p_module != NULL);
    extension_t *ext = FindTestExtension(mgr);

    extension_Activate(mgr, ext);
    vlc_sem_wait(sem_load);

    /* The player does not wait for the blocked script */
    vlc_player_Lock(player);
    vlc_player_SetCurrentMedia(player, item);
    vlc_player_Unlock(player);

    if (deactivate)
        extension_Deactivate(mgr, ext);

    /* The close interrupts the script */
    module_unneed(mgr, mgr->p_module);

    /* The player does not notify the closed extension */
    ClearMedia(player);
    input_item_Release(item);
}

/* Buttons of the dialog of the script, in the order of their creation */
enum
{
    BUTTON_DELETE,
    BUTTON_REPLACE,
    BUTTON_DELETED,
};

struct dialog_ctx
{
    extension_dialog_t *dialog;
    unsigned clicks;
    unsigned deleted_clicks;
    vlc_sem_t sem_update;
    vlc_sem_t sem_meta;
};

static void OnDialogUpdate(extension_dialog_t *dialog, void *opaque)
{
    struct dialog_ctx *ctx = opaque;

    /* There is no UI to release: p_sys_intf is never set */
    ctx->dialog = dialog->b_kill ? NULL : dialog;
    vlc_sem_post(&ctx->sem_update);
}

static void ClickButton(struct dialog_ctx *ctx, int button)
{
    extension_dialog_t *dialog = ctx->dialog;
    assert(dialog != NULL);
    assert(button < dialog->widgets.i_size);
    extension_WidgetClicked(dialog, dialog->widgets.p_elems[button]);
}

/* Called from the script, before it destroys widgets */
static int OnClick(vlc_object_t *obj, const char *name,
        vlc_value_t oldv, vlc_value_t newv, void *opaque)
{
    (void)obj; (void)name; (void)oldv; (void)newv;
    struct dialog_ctx *ctx = opaque;

    switch (ctx->clicks++)
    {
        case 0: /* The script deletes BUTTON_DELETED only */
            ClickButton(ctx, BUTTON_DELETED);
            ClickButton(ctx, BUTTON_REPLACE);
            break;
        case 1: /* The script replaces the dialog */
            ClickButton(ctx, BUTTON_DELETE);
            break;
    }
    return VLC_SUCCESS;
}

static int OnDeletedClick(vlc_object_t *obj, const char *name,
        vlc_value_t oldv, vlc_value_t newv, void *opaque)
{
    (void)obj; (void)name; (void)oldv; (void)newv;
    struct dialog_ctx *ctx = opaque;
    ctx->deleted_clicks++;
    return VLC_SUCCESS;
}

/* Called from the script, before it destroys the dialog */
static int OnMenu(vlc_object_t *obj, const char *name,
        vlc_value_t oldv, vlc_value_t newv, void *opaque)
{
    (void)obj; (void)name; (void)oldv; (void)newv;
    struct dialog_ctx *ctx = opaque;

    ClickButton(ctx, BUTTON_DELETED);
    /* Let the extension thread take the click from the queue. It then waits
     * for the end of the script. */
    vlc_tick_sleep(VLC_TICK_FROM_MS(100));
    return VLC_SUCCESS;
}

/* Destroys widgets while clicks on them are queued */
static void TestDestroyedWidgets(extensions_manager_t *mgr, extension_t *ext)
{
    vlc_object_t *libvlc = (vlc_object_t *)vlc_object_instance(mgr);
    struct dialog_ctx ctx = { .dialog = NULL };
    vlc_sem_init(&ctx.sem_update, 0);
    vlc_sem_init(&ctx.sem_meta, 0);

    vlc_dialog_provider_set_ext_callback(mgr, OnDialogUpdate, &ctx);
    var_AddCallback(libvlc, "test-lua-click", OnClick, &ctx);
    var_AddCallback(libvlc, "test-lua-click-deleted", OnDeletedClick, &ctx);
    var_AddCallback(libvlc, "test-lua-meta-changed", OnLuaEventTriggered,
                    &ctx.sem_meta);

    extension_TriggerMenu(mgr, ext, 1);
    vlc_sem_wait(&ctx.sem_update);
    ClickButton(&ctx, BUTTON_DELETE);

    /* Wait for the widget deletion, then for the deletion of the dialog and
     * the creation of the new one */
    for (int i = 0; i < 3; i++)
        vlc_sem_wait(&ctx.sem_update);

    /* This is queued after all the clicks */
    extension_MetaChanged(mgr, ext);
    vlc_sem_wait(&ctx.sem_meta);

    /* Only the clicks on the living widgets reached the script */
    assert(ctx.clicks == 2);
    assert(ctx.deleted_clicks == 0);

    /* Destroy the dialog from this thread, while the extension thread is about
     * to handle a click on it */
    var_AddCallback(libvlc, "test-lua-menu", OnMenu, &ctx);
    char **titles = NULL;
    uint16_t *ids = NULL;
    int ret = extension_GetMenu(mgr, ext, &titles, &ids);
    assert(ret == VLC_SUCCESS);
    assert(ctx.dialog == NULL);
    for (size_t i = 0; titles[i] != NULL; i++)
        free(titles[i]);
    free(titles);
    free(ids);
    var_DelCallback(libvlc, "test-lua-menu", OnMenu, &ctx);

    extension_MetaChanged(mgr, ext);
    vlc_sem_wait(&ctx.sem_meta);
    assert(ctx.deleted_clicks == 0);

    var_DelCallback(libvlc, "test-lua-click", OnClick, &ctx);
    var_DelCallback(libvlc, "test-lua-click-deleted", OnDeletedClick, &ctx);
    var_DelCallback(libvlc, "test-lua-meta-changed", OnLuaEventTriggered,
                    &ctx.sem_meta);
    vlc_dialog_provider_set_ext_callback(mgr, NULL, NULL);
}

static int OpenIntf(vlc_object_t *root)
{
    vlc_object_t *libvlc = (vlc_object_t*)vlc_object_instance(root);
    var_Create(libvlc, "test-lua-activate", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-deactivate", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-input-changed", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-load", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-block", VLC_VAR_BOOL);
    var_Create(libvlc, "test-lua-click", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-click-deleted", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-menu", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);
    var_Create(libvlc, "test-lua-meta-changed", VLC_VAR_STRING | VLC_VAR_ISCOMMAND);

    intf_thread_t *intf = (intf_thread_t*)root;
    extensions_manager_t *mgr =
        vlc_object_create(root, sizeof *mgr);
    assert(mgr);

    setenv("VLC_USERDATA_PATH", TOP_SRCDIR "/test/modules/", 1);

    vlc_playlist_t *playlist = vlc_intf_GetMainPlaylist(intf);
    vlc_player_t *player = vlc_playlist_GetPlayer(playlist);
    mgr->player = player;
    mgr->p_module = module_need(mgr, "extension", "lua", true);

    if (mgr->p_module == NULL)
    {
        exitcode = 77;
        goto end;
    }

    vlc_sem_t sem_input, sem_activate, sem_deactivate;
    vlc_sem_init(&sem_input, 0);
    vlc_sem_init(&sem_activate, 0);
    vlc_sem_init(&sem_deactivate, 0);

    var_AddCallback(libvlc, "test-lua-activate", OnLuaEventTriggered, &sem_activate);
    var_AddCallback(libvlc, "test-lua-deactivate", OnLuaEventTriggered, &sem_deactivate);
    var_AddCallback(libvlc, "test-lua-input-changed", OnLuaEventTriggered, &sem_input);

    extension_t *ext = FindTestExtension(mgr);
    extension_Activate(mgr, ext);
    vlc_sem_wait(&sem_activate);

    vlc_player_Lock(player);
    input_item_t *item = input_item_New(
            "mock://length=100000000000000000", // TODO: make it infinite
            "lua_test_sample");
    vlc_player_SetCurrentMedia(player, item);
    vlc_player_Start(player);
    vlc_player_Unlock(player);

    vlc_sem_wait(&sem_input);

    /* Activated again while the deactivation is still queued or running */
    extension_Deactivate(mgr, ext);
    extension_Activate(mgr, ext);
    vlc_sem_wait(&sem_deactivate);
    vlc_sem_wait(&sem_activate);
    while (!extension_IsActivated(mgr, ext))
        vlc_tick_sleep(VLC_TICK_FROM_MS(10));

    TestDestroyedWidgets(mgr, ext);

    extension_Deactivate(mgr, ext);
    vlc_sem_wait(&sem_deactivate);

    var_DelCallback(libvlc, "test-lua-activate", OnLuaEventTriggered, &sem_activate);
    var_DelCallback(libvlc, "test-lua-deactivate", OnLuaEventTriggered, &sem_deactivate);
    var_DelCallback(libvlc, "test-lua-input-changed", OnLuaEventTriggered, &sem_input);

    module_unneed(mgr, mgr->p_module);
    input_item_Release(item);

    ClearMedia(player);

    vlc_sem_t sem_load;
    vlc_sem_init(&sem_load, 0);
    var_AddCallback(libvlc, "test-lua-load", OnLuaEventTriggered, &sem_load);
    var_SetBool(libvlc, "test-lua-block", true);

    TestBlockedLoad(mgr, &sem_load, false);
    /* Deactivated while it is loaded */
    TestBlockedLoad(mgr, &sem_load, true);

    var_DelCallback(libvlc, "test-lua-load", OnLuaEventTriggered, &sem_load);
end:
    vlc_object_delete(mgr);
    return VLC_SUCCESS;
}

/** Inject the mocked modules as a static plugin: **/
vlc_module_begin()
    set_callback(OpenIntf)
    set_capability("interface", 0)
vlc_module_end()

VLC_EXPORT const vlc_plugin_cb vlc_static_modules[] = {
    VLC_SYMBOL(vlc_entry),
    NULL
};


int main(void)
{
    test_init();

    const char * const args[] = {
        "-vvv", "--vout=dummy", "--aout=dummy", "--text-renderer=dummy",
        "--no-auto-preparse",
    };

    libvlc_instance_t *vlc = libvlc_new(ARRAY_SIZE(args), args);

    libvlc_InternalAddIntf(vlc->p_libvlc_int, MODULE_STRING);
    libvlc_InternalPlay(vlc->p_libvlc_int);

    libvlc_release(vlc);
    return 0;
}
