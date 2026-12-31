/*****************************************************************************
 * extension_thread.c: Extensions Manager, Threads manager (no Lua here)
 *****************************************************************************
 * Copyright (C) 2009-2010 VideoLAN and authors
 *
 * Authors: Jean-Philippe André < jpeg # videolan.org >
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston MA 02110-1301, USA.
 *****************************************************************************/

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "vlc.h"
#include "extension.h"
#include "assert.h"

#include <vlc_common.h>
#include <vlc_messages.h>
#include <vlc_player.h>

struct thread_sys_t
{
    extensions_manager_t *p_mgr;
    extension_t *p_ext;
};

/** Thread Run */
static void* Run( void *data );

/**
 * Player listeners
 */

static void
OnCurrentMediaChanged(vlc_player_t *player,
                      input_item_t *new_media,
                      void *opaque)
{
    (void)player; (void)new_media;
    extension_t *ext = opaque;
    struct lua_extension *sys = ext->p_sys;

    /* The player is locked: do not wait for the running script, which may
     * be waiting for the player. */

    // Tell the script the input changed
    if (sys->i_capabilities & EXT_INPUT_LISTENER)
        PushCommandUnique(ext, CMD_SET_INPUT);
}

/* MUST be called with the player locked */
static void RemovePlayerListenerLocked(struct lua_extension *sys)
{
    if (sys->player_listener != NULL)
    {
        vlc_player_RemoveListener(sys->p_mgr->player, sys->player_listener);
        sys->player_listener = NULL;
    }
}

/* MUST be called without command_lock held */
void RemovePlayerListener(extension_t *p_ext)
{
    struct lua_extension *sys = p_ext->p_sys;
    vlc_player_t *player = sys->p_mgr->player;

    vlc_player_Lock(player);
    RemovePlayerListenerLocked(sys);
    vlc_player_Unlock(player);
}

/* Forgets what was left by a thread that ended or was not started */
static void ResetThread(struct lua_extension *sys)
{
    vlc_mutex_lock(&sys->command_lock);
    FreeCommands(sys->command);
    sys->command = NULL;
    sys->b_exiting = true;
    sys->b_activated = false;
    sys->b_activating = false;
    sys->b_deactivating = false;
    vlc_mutex_unlock(&sys->command_lock);
    sys->b_thread_running = false;
}

/**
 * Activate an extension
 * @param p_ext Extension to activate
 * @return The usual VLC return codes
 **/
int Activate(extension_t *p_ext)
{
    assert( p_ext != NULL );

    struct lua_extension *sys = p_ext->p_sys;
    assert(sys != NULL);
    extensions_manager_t *mgr = sys->p_mgr;

    if (sys->b_thread_running)
    {
        vlc_mutex_lock(&sys->command_lock);
        bool killed = sys->b_exiting;
        bool ended = sys->b_thread_ended;
        vlc_mutex_unlock(&sys->command_lock);

        if (killed)
        {
            /* Do not wait for a script that is still stuck */
            if (!ended)
                return VLC_EGENERIC;
            vlc_join(sys->thread, NULL);
            /* The watch timer kills the extension without removing its player
             * listener, which would still queue commands */
            RemovePlayerListener(p_ext);
            ResetThread(sys);
        }
    }

    vlc_mutex_lock(&sys->command_lock);
    if (sys->b_activating)
    {
        vlc_mutex_unlock(&sys->command_lock);
        return VLC_SUCCESS;
    }
    if (!sys->b_activated || sys->b_deactivating)
    {
        struct command_t *cmd = calloc(1, sizeof(*cmd));
        if (!cmd)
        {
            vlc_mutex_unlock(&sys->command_lock);
            return VLC_ENOMEM;
        }
        cmd->i_command = CMD_ACTIVATE; /* No params */

        /* A deactivation may still be queued: activate again after it */
        struct command_t **last = &sys->command;
        while (*last != NULL)
            last = &(*last)->next;
        *last = cmd;

        if (sys->b_thread_running)
        {
            vlc_debug(p_ext->logger, "Reactivating extension %s", p_ext->psz_title);
            vlc_cond_signal(&sys->wait);
        }
        sys->b_activating = true;
    }
    vlc_mutex_unlock(&sys->command_lock);

    if (!sys->b_thread_running)
    {
        vlc_debug(p_ext->logger, "Activating extension '%s'", p_ext->psz_title);
        sys->b_exiting = false;
        sys->b_thread_ended = false;
        if (vlc_clone(&sys->thread, Run, p_ext) != VLC_SUCCESS)
        {
            ResetThread(sys);
            return VLC_ENOMEM;
        }
        sys->b_thread_running = true;
    }

    /* Setup the listeners on the player object. */
    static const struct vlc_player_cbs player_cbs =
    {
        .on_current_media_changed = OnCurrentMediaChanged,
    };

    vlc_player_Lock(mgr->player);
    /* The activation may already have failed in the extension thread, which
     * will not remove the listener again. */
    vlc_mutex_lock(&sys->command_lock);
    bool active = sys->b_activating
               || (sys->b_activated && !sys->b_deactivating);
    vlc_mutex_unlock(&sys->command_lock);
    bool success = true;
    if (active && sys->player_listener == NULL)
    {
        sys->player_listener =
            vlc_player_AddListener(mgr->player, &player_cbs, p_ext);
        success = sys->player_listener != NULL;
    }
    vlc_player_Unlock(mgr->player);

    if (!success)
        goto error_listener;

    return VLC_SUCCESS;
error_listener:
    vlc_mutex_lock(&sys->command_lock);
    sys->b_exiting = true;
    vlc_cond_signal(&sys->wait);
    vlc_mutex_unlock(&sys->command_lock);
    vlc_join(sys->thread, NULL);
    ResetThread(sys);
    return VLC_ENOMEM;
}

void FreeCommands( struct command_t *command )
{
    while (command) {
        struct command_t *next = command->next;
        switch( command->i_command )
        {
            case CMD_ACTIVATE:
            case CMD_DEACTIVATE:
            case CMD_CLICK:
                /* No extra memory to free */
                break;
            case CMD_TRIGGERMENU:
            case CMD_PLAYING_CHANGED:
                free( command->data[0] ); // free allocated data
                break;
            default:
                break;
        }
        free(command);
        command = next;
    }
}

/* Drops the queued clicks on a widget, or on all of them if it is NULL. The
 * thread may have taken a click already, and wait for running_lock.
 * MUST be called with command_lock held. */
static void DropClicks( struct lua_extension *sys,
                        const extension_widget_t *p_widget )
{
    vlc_mutex_assert(&sys->command_lock);

    struct command_t *current = sys->current;
    if (current != NULL && current->i_command == CMD_CLICK
     && (p_widget == NULL || current->data[0] == p_widget))
        current->data[0] = NULL;

    struct command_t **pp = &sys->command;
    while (*pp != NULL)
    {
        struct command_t *cmd = *pp;
        if (cmd->i_command == CMD_CLICK
         && (p_widget == NULL || cmd->data[0] == p_widget))
        {
            *pp = cmd->next;
            cmd->next = NULL; /* for FreeCommands() */
            FreeCommands(cmd);
        }
        else
            pp = &cmd->next;
    }
}

/* MUST be called without command_lock held, once the UI has released the
 * widget and before it is freed */
void DropWidgetClicks( extension_t *p_ext, const extension_widget_t *p_widget )
{
    struct lua_extension *sys = p_ext->p_sys;

    vlc_mutex_lock(&sys->command_lock);
    DropClicks(sys, p_widget);
    vlc_mutex_unlock(&sys->command_lock);
}

bool QueueDeactivateCommand( extension_t *p_ext )
{
    struct lua_extension *sys = p_ext->p_sys;
    vlc_mutex_assert(&sys->command_lock);

    struct command_t *cmd = calloc( 1, sizeof( struct command_t ) );
    if( unlikely( cmd == NULL ) )
        return false;
    /* Free the list of commands */
    if (sys->command != NULL)
        FreeCommands(sys->command->next);

    /* Push command */

    cmd->i_command = CMD_DEACTIVATE;
    if (sys->command)
        sys->command->next = cmd;
    else
        sys->command = cmd;

    sys->b_deactivating = true;
    sys->b_activating = false;
    vlc_cond_signal(&sys->wait);

    return true;
}

/* Queues the deactivation and removes the player listener. The player stays
 * locked, so that the listener of a new activation is not removed instead.
 * MUST be called without command_lock held. */
bool QueueDeactivation( extension_t *p_ext )
{
    struct lua_extension *sys = p_ext->p_sys;
    vlc_player_t *player = sys->p_mgr->player;

    vlc_player_Lock(player);
    vlc_mutex_lock(&sys->command_lock);
    bool b_success = QueueDeactivateCommand( p_ext );
    vlc_mutex_unlock(&sys->command_lock);
    RemovePlayerListenerLocked(sys);
    vlc_player_Unlock(player);
    return b_success;
}

/** Deactivate this extension: pushes immediate command and drops queued */
int Deactivate( extensions_manager_t *p_mgr, extension_t *p_ext )
{
    struct lua_extension *sys = p_ext->p_sys;

    vlc_mutex_lock(&sys->command_lock);
    if (!sys->b_activated && !sys->b_activating)
    {
        vlc_mutex_unlock(&sys->command_lock);
        return VLC_SUCCESS;
    }

    if (sys->b_exiting)
    {
        vlc_mutex_unlock(&sys->command_lock);
        return VLC_EGENERIC;
    }

    if (sys->p_progress_id != NULL)
    {
        // Extension is stuck, kill it now
        vlc_dialog_release(p_mgr, sys->p_progress_id);
        sys->p_progress_id = NULL;
        KillExtension(p_ext);
        vlc_mutex_unlock(&sys->command_lock);
        RemovePlayerListener(p_ext);
        return VLC_SUCCESS;
    }

    vlc_mutex_unlock(&sys->command_lock);

    return QueueDeactivation( p_ext ) ? VLC_SUCCESS : VLC_ENOMEM;
}

/* MUST be called with command_lock held */
void KillExtension(extension_t *p_ext)
{
    struct lua_extension *sys = p_ext->p_sys;
    vlc_debug(p_ext->logger, "Killing extension now");
    if (sys->dtable.interrupt != NULL)
        vlclua_fd_interrupt(&sys->dtable);
    sys->b_activated = false;
    sys->b_exiting = true;
    vlc_cond_signal(&sys->wait);
}

/** Push a UI command */
int PushCommand__( extension_t *p_ext,  bool b_unique, command_type_e i_command,
                   va_list args )
{
    struct lua_extension *sys = p_ext->p_sys;
    /* Create command */
    struct command_t *cmd = calloc( 1, sizeof( struct command_t ) );
    if( unlikely( cmd == NULL ) )
        return VLC_ENOMEM;
    cmd->i_command = i_command;
    switch( i_command )
    {
        case CMD_CLICK:
            cmd->data[0] = va_arg( args, void* );
            break;
        case CMD_TRIGGERMENU:
            {
                int *pi = malloc( sizeof( int ) );
                if( !pi )
                {
                    free( cmd );
                    return VLC_ENOMEM;
                }
                *pi = va_arg( args, int );
                cmd->data[0] = pi;
            }
            break;
        case CMD_PLAYING_CHANGED:
            {
                int *pi = malloc( sizeof( int ) );
                if( !pi )
                {
                    free( cmd );
                    return VLC_ENOMEM;
                }
                *pi = va_arg( args, int );
                cmd->data[0] = pi;
            }
            break;
        case CMD_CLOSE:
        case CMD_SET_INPUT:
        case CMD_UPDATE_META:
            // Nothing to do here
            break;
        default:
            msg_Dbg(sys->p_mgr, "Unknown command send to extension: %d",
                    i_command);
            break;
    }

    vlc_mutex_lock(&sys->command_lock);

    /* Push command to the end of the queue */
    struct command_t *last = sys->command;
    if( !last )
    {
        sys->command = cmd;
    }
    else
    {
        bool b_skip = false;
        while( last->next != NULL )
        {
            if( b_unique && last->i_command == i_command )
            {
                // Do not push this 'unique' command a second time
                b_skip = !memcmp( last->data, cmd->data, sizeof( cmd->data ) );
                break;
            }
            else
            {
                last = last->next;
            }
        }
        if( !b_skip )
        {
            last->next = cmd;
        }
        else
        {
            FreeCommands( cmd );
        }
    }

    vlc_cond_signal(&sys->wait);
    vlc_mutex_unlock(&sys->command_lock);
    return VLC_SUCCESS;
}

/* Thread loop */
static void* Run( void *data )
{
    extension_t *p_ext = data;
    struct lua_extension *sys = p_ext->p_sys;
    extensions_manager_t *p_mgr = sys->p_mgr;

    vlc_thread_set_name("vlc-lua-ext");

    /* A killed extension keeps its state, start again from the script */
    vlc_mutex_lock(&sys->running_lock);
    lua_ExtensionCloseState( p_ext );
    vlc_mutex_unlock(&sys->running_lock);

    vlc_mutex_lock(&sys->command_lock);
    /* The widgets were destroyed with the Lua state */
    DropClicks(sys, NULL);

    while (!sys->b_exiting || (sys->command && sys->command->i_command == CMD_DEACTIVATE))
    {
        struct command_t *cmd = sys->command;

        /* Pop command in front */
        if( cmd == NULL )
        {
            vlc_cond_wait(&sys->wait, &sys->command_lock);
            continue;
        }
        sys->command = cmd->next;
        cmd->next = NULL; /* unlink command (for FreeCommands()) */
        sys->current = cmd;
        // Create watch timer
        vlc_timer_schedule(sys->timer, false, WATCH_TIMER_PERIOD,
                           VLC_TIMER_FIRE_ONCE);
        vlc_mutex_unlock(&sys->command_lock);

        /* Run command */
        vlc_mutex_lock(&sys->running_lock);
        if (sys->L == NULL && cmd->i_command != CMD_ACTIVATE
                           && cmd->i_command != CMD_DEACTIVATE)
        {
            /* The Lua state was closed by a deactivation: do not reload the
             * script (nor touch the destroyed widgets) for a stale command. */
            vlc_debug(p_ext->logger, "Dropping command %d of deactivated "
                      "extension '%s'", cmd->i_command, p_ext->psz_name);
        }
        else switch( cmd->i_command )
        {
            case CMD_ACTIVATE:
            {
                if( lua_ExecuteFunction( p_mgr, p_ext, "activate", LUA_END ) < 0 )
                {
                    msg_Err( p_mgr, "Could not activate extension!" );
                    QueueDeactivation( p_ext );
                    break;
                }
                vlc_mutex_lock(&sys->command_lock);
                /* May have been killed meanwhile */
                sys->b_activated = !sys->b_exiting;
                /* If a deactivation is queued, b_activating belongs to a new
                 * activation queued after it */
                if (!sys->b_deactivating)
                    sys->b_activating = false;
                vlc_mutex_unlock(&sys->command_lock);
                break;
            }

            case CMD_DEACTIVATE:
            {
                vlc_debug(p_ext->logger, "Deactivating '%s'", p_ext->psz_title);
                if( lua_ExtensionDeactivate( p_mgr, p_ext ) < 0 )
                {
                    vlc_warning(p_ext->logger, "Extension '%s' did not deactivate properly",
                                p_ext->psz_title);
                }
                vlc_mutex_lock(&sys->command_lock);
                DropClicks(sys, NULL);
                sys->b_activated = false;
                /* Another deactivation can be queued after an activation */
                sys->b_deactivating = false;
                for (struct command_t *c = sys->command; c != NULL; c = c->next)
                    if (c->i_command == CMD_DEACTIVATE)
                        sys->b_deactivating = true;
                vlc_mutex_unlock(&sys->command_lock);
                break;
            }

            case CMD_CLOSE:
            {
                lua_ExecuteFunction( p_mgr, p_ext, "close", LUA_END );
                break;
            }

            case CMD_CLICK:
            {
                /* Widgets are only destroyed with running_lock held */
                extension_widget_t *p_widget = cmd->data[0];
                if( p_widget == NULL )
                {
                    vlc_debug(p_ext->logger, "Dropping click on a destroyed "
                              "widget of '%s'", p_ext->psz_name);
                    break;
                }
                vlc_debug(p_ext->logger, "Clicking '%s': '%s'",
                         p_ext->psz_name, p_widget->psz_text);
                if( lua_ExtensionWidgetClick( p_mgr, p_ext, p_widget ) < 0 )
                    vlc_debug(p_ext->logger, "Could not translate click");
                break;
            }

            case CMD_TRIGGERMENU:
            {
                int *pi_id = cmd->data[0];
                assert( pi_id );
                vlc_debug(p_ext->logger, "Trigger menu %d of '%s'",
                          *pi_id, p_ext->psz_name);
                lua_ExtensionTriggerMenu( p_mgr, p_ext, *pi_id );
                break;
            }

            case CMD_SET_INPUT:
            {
                lua_ExecuteFunction( p_mgr, p_ext, "input_changed", LUA_END );
                break;
            }

            case CMD_UPDATE_META:
            {
                lua_ExecuteFunction( p_mgr, p_ext, "meta_changed", LUA_END );
                break;
            }

            case CMD_PLAYING_CHANGED:
            {
                lua_ExecuteFunction( p_mgr, p_ext, "playing_changed",
                        LUA_NUM, *((int *)cmd->data[0]), LUA_END );
                break;
            }

            default:
            {
                msg_Dbg( p_mgr, "Unknown command in extension command queue: %d",
                         cmd->i_command );
                break;
            }
        }
        vlc_mutex_unlock(&sys->running_lock);

        vlc_mutex_lock(&sys->command_lock);
        sys->current = NULL;
        FreeCommands( cmd );
        // Reset watch timer and timestamp
        if (sys->p_progress_id != NULL)
        {
            vlc_dialog_release(p_mgr, sys->p_progress_id);
            sys->p_progress_id = NULL;
        }
        vlc_timer_disarm(sys->timer);
    }

    sys->b_thread_ended = true;
    vlc_mutex_unlock(&sys->command_lock);
    msg_Dbg( p_mgr, "Extension thread end: '%s'", p_ext->psz_title );

    // Note: At this point, the extension should be deactivated
    return NULL;
}
