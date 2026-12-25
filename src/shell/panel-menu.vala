/*
 * Copyright 2026 Emanuel Helms
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Marco's panel-main-menu binding (Alt+F1). Marco sends mate-panel the
 * _MATE_PANEL_ACTION_MAIN_MENU client message; here the panel is asked
 * over D-Bus, org.mate.Panel.Shell.ShowMainMenu. Its menu is a popup with
 * a grab, and a grab names the input event that opened it. The panel saw
 * none, the binding's key stayed here, so the process that is asked may
 * take its next grab without one, until shortly after it has answered.
 * The next request, the lock screen and an exclusive surface that takes
 * the keyboard end that permission at once.
 */

namespace Polo.Shell {
    public class PanelMenu : GLib.Object {
        private const string NAME = "org.mate.Panel";
        private const string PATH = "/org/mate/panel/Shell";
        private const string INTERFACE = "org.mate.Panel.Shell";
        /* How long the panel has to answer, and then to open its menu. */
        private const int CALL_MS = 2000;
        private const uint AFTER_REPLY_MS = 500;

        private Backend.Server server;
        private LayerShell layer_shell;
        private Backend.Seat? permitted = null;
        private uint timeout = 0;
        /* Counts the requests: only the latest one may hold the permission,
         * and withdraw () makes every request under way an earlier one. */
        private uint latest = 0;

        public PanelMenu (Backend.Server server, LayerShell layer_shell) {
            this.server = server;
            this.layer_shell = layer_shell;
            server.lock_state_changed.connect (on_lock_state_changed);
            layer_shell.exclusive_focus.connect (withdraw);
        }

        public void shutdown () {
            server.lock_state_changed.disconnect (on_lock_state_changed);
            layer_shell.exclusive_focus.disconnect (withdraw);
            withdraw ();
        }

        public void show (Backend.Seat seat) {
            withdraw ();
            ask.begin (seat, latest);
        }

        /* The menu of an earlier request must not get the keyboard now. */
        private void withdraw () {
            latest++;
            revoke ();
        }

        private void on_lock_state_changed (int state) {
            if (state != Backend.LockState.UNLOCKED) {
                withdraw ();
            }
        }

        private void revoke () {
            if (timeout != 0) {
                GLib.Source.remove (timeout);
                timeout = 0;
            }
            if (permitted != null) {
                permitted.permit_popup_grab (null);
                permitted = null;
            }
        }

        private async void ask (Backend.Seat seat, uint request) {
            try {
                var bus = yield GLib.Bus.get (GLib.BusType.SESSION);
                /* The unique name: the process looked up is the one asked. */
                var reply = yield bus.call ("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                            "GetNameOwner", new GLib.Variant ("(s)", NAME),
                                            new GLib.VariantType ("(s)"), GLib.DBusCallFlags.NONE, CALL_MS);
                string owner;
                reply.get ("(s)", out owner);
                reply = yield bus.call ("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                        "GetConnectionUnixProcessID", new GLib.Variant ("(s)", owner),
                                        new GLib.VariantType ("(u)"), GLib.DBusCallFlags.NONE, CALL_MS);
                uint32 pid;
                reply.get ("(u)", out pid);
                /* As Ctrl+Alt+Tab: an exclusive surface or the lock screen keeps the keyboard. */
                if (request != latest || layer_shell.keyboard_reserved ()) {
                    return;
                }
                unowned Backend.Client? client = layer_shell.panel_client ((int) pid);
                if (client == null) {
                    Logging.scope (LogDomain.INPUT).warning (
                        "the owner of %s (process %u) shows no panel; not asked for its main menu", NAME, pid);
                    return;
                }
                revoke ();
                permitted = seat;
                seat.permit_popup_grab (client);
                yield bus.call (owner, PATH, INTERFACE, "ShowMainMenu", null, null,
                                GLib.DBusCallFlags.NO_AUTO_START, CALL_MS);
                if (request == latest) {
                    timeout = GLib.Timeout.add (AFTER_REPLY_MS, () => {
                        timeout = 0;
                        revoke ();
                        return GLib.Source.REMOVE;
                    });
                }
            } catch (GLib.Error e) {
                if (request == latest) {
                    revoke ();
                }
                Logging.scope (LogDomain.INPUT).warning ("cannot ask the panel for its main menu: %s", e.message);
            }
        }
    }
}
