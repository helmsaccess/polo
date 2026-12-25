/*
 * Copyright 2026 Kerem Soke
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

namespace Polo.Protocols {
    public class SessionLock : GLib.Object {
        private const string POLO_SESSION_SCHEMA = "org.mate.polo.session";
        private const string SCREENSAVER_SCHEMA = "org.mate.screensaver";
        private const string SCREENSAVER = "org.mate.ScreenSaver";
        private const string SCREENSAVER_PATH = "/org/mate/ScreenSaver";

        public signal void shown ();

        private Backend.Server server;
        private Spawn spawn;
        private Dbus.Presence? presence;
        private GLib.Settings? polo_session = null;
        private GLib.Settings? screensaver = null;
        private GLib.Subprocess? locker = null;
        private Backend.PixelBuffer? prompt = null;
        private GLib.Cancellable cancellable = new GLib.Cancellable ();
        private uint idle_timer = 0;

        public SessionLock (Backend.Server server, Spawn spawn, Dbus.Presence? presence) {
            this.server = server;
            this.spawn = spawn;
            this.presence = presence;
            polo_session = settings_if_installed (POLO_SESSION_SCHEMA);
            screensaver = settings_if_installed (SCREENSAVER_SCHEMA);
            server.lock_state_changed.connect (on_lock_state_changed);
            server.lock_restart_requested.connect (on_restart_requested);
            if (presence != null) {
                presence.notify["status"].connect (on_presence_status);
            }
        }

        public void shutdown () {
            cancellable.cancel ();
            server.lock_state_changed.disconnect (on_lock_state_changed);
            server.lock_restart_requested.disconnect (on_restart_requested);
            if (presence != null) {
                presence.notify["status"].disconnect (on_presence_status);
            }
            stop_idle_timer ();
            hide_prompt ();
        }

        private static GLib.Settings? settings_if_installed (string id) {
            var source = GLib.SettingsSchemaSource.get_default ();
            var schema = source != null ? source.lookup (id, true) : null;
            return schema != null ? new GLib.Settings.full (schema, null, null) : null;
        }

        private bool screensaver_flag (string key) {
            return screensaver != null && screensaver.settings_schema.has_key (key) &&
                   screensaver.get_boolean (key);
        }

        private string[]? locker_argv () {
            if (polo_session == null || !polo_session.settings_schema.has_key ("locker-command")) {
                return null;
            }
            string command = polo_session.get_string ("locker-command").strip ();
            string[] argv = {};
            try {
                if (command == "" || !GLib.Shell.parse_argv (command, out argv)) {
                    return null;
                }
            } catch (GLib.ShellError e) {
                Logging.scope (LogDomain.POLO).warning ("locker-command: %s", e.message);
                return null;
            }
            return GLib.Environment.find_program_in_path (argv[0]) != null ? argv : null;
        }

        private async bool screensaver_running () {
            try {
                var bus = yield GLib.Bus.get (GLib.BusType.SESSION, cancellable);
                var reply = yield bus.call ("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                            "NameHasOwner", new GLib.Variant ("(s)", SCREENSAVER),
                                            new GLib.VariantType ("(b)"), GLib.DBusCallFlags.NONE, 5000,
                                            cancellable);
                bool owned;
                reply.get ("(b)", out owned);
                return owned;
            } catch (GLib.Error e) {
                return false;
            }
        }

        /* mate-screensaver never replies to Lock: it locks while it handles the call, so GetActive,
         * which it handles next, tells whether it did. It stays inactive when the administrator
         * disabled locking. When it cannot grab the keyboard and pointer, it retries for about
         * 12 s inside the Lock handler, so GetActive times out first. */
        private async bool screensaver_lock () throws GLib.Error {
            var bus = yield GLib.Bus.get (GLib.BusType.SESSION, cancellable);
            var request = new GLib.DBusMessage.method_call (SCREENSAVER, SCREENSAVER_PATH, SCREENSAVER, "Lock");
            request.set_flags (GLib.DBusMessageFlags.NO_REPLY_EXPECTED);
            bus.send_message (request, GLib.DBusSendMessageFlags.NONE, null);
            var reply = yield bus.call (SCREENSAVER, SCREENSAVER_PATH, SCREENSAVER, "GetActive", null,
                                        new GLib.VariantType ("(b)"), GLib.DBusCallFlags.NONE, 5000,
                                        cancellable);
            bool active;
            reply.get ("(b)", out active);
            return active;
        }

        public async void lock_screen () {
            unowned LogScope log = Logging.scope (LogDomain.POLO);
            if (server.get_lock_state () != Backend.LockState.UNLOCKED) {
                shown ();
                return;
            }
            bool screensaver = yield screensaver_running ();
            if (cancellable.is_cancelled ()) {
                return;
            }
            if (screensaver) {
                try {
                    if (!yield screensaver_lock ()) {
                        log.warning ("Couldn't lock screen: mate-screensaver is not active after Lock");
                        tell (_("The screen is not locked: the screen saver did not lock it."));
                    }
                } catch (GLib.Error e) {
                    log.warning ("Couldn't lock screen: %s", e.message);
                    if (e is GLib.IOError.TIMED_OUT) {
                        tell (_("The screen may not be locked: the screen saver did not answer."));
                    } else if (!(e is GLib.IOError.CANCELLED)) {
                        tell (_("The screen is not locked: the screen saver reported an error."));
                    }
                }
                shown ();
                return;
            }
            if (!start_locker ()) {
                log.warning ("Couldn't find any screen locker: mate-screensaver is not running and " +
                             "org.mate.polo.session locker-command is not installed");
                tell (_("The screen is not locked: no screen locker could be started."));
                shown ();
            }
        }

        /* What the screen shows or fails to show is otherwise silent: the shell UI announces OSD text. */
        private void tell (string text) {
            server.get_shell_ui ().show_osd (Backend.OsdKind.MESSAGE, null, "dialog-warning-symbolic", text, -1);
        }

        public void unlock_requested () {
            if (server.get_lock_state () != Backend.LockState.UNLOCKED) {
                Logging.scope (LogDomain.POLO).info ("logind asked to unlock the session");
                server.force_unlock ();
            }
        }

        private bool start_locker () {
            string[]? argv = locker_argv ();
            if (argv == null) {
                return false;
            }
            if (locker != null) {
                locker.force_exit ();
                locker = null;
            }
            var pinned = Policy.TrustRules.pinned_argv (argv, false);
            if (pinned == null) {
                Logging.scope (LogDomain.POLO).warning ("not trusting the locker: %s is not a program owned by root",
                                                        argv[0]);
            }
            try {
                locker = spawn.launch (pinned ?? argv, pinned != null ? SpawnFlags.TRUSTED : SpawnFlags.NONE);
            } catch (GLib.Error e) {
                Logging.scope (LogDomain.POLO).warning ("cannot start %s: %s", argv[0], e.message);
                return false;
            }
            return true;
        }

        private void on_lock_state_changed (int state) {
            switch ((Backend.LockState) state) {
                case Backend.LockState.LOCKED:
                    hide_prompt ();
                    shown ();
                    break;
                case Backend.LockState.ABANDONED:
                    Logging.scope (LogDomain.POLO).warning ("the screen locker went away; the session stays locked");
                    bool can_restart = locker_argv () != null;
                    show_prompt (can_restart);
                    tell (prompt_text (can_restart).replace ("\n", " "));
                    break;
                case Backend.LockState.UNLOCKED:
                    hide_prompt ();
                    locker = null;
                    break;
                default:
                    break;
            }
        }

        private void on_restart_requested () {
            if (server.get_lock_state () == Backend.LockState.ABANDONED) {
                start_locker ();
            }
        }

        private static string prompt_text (bool can_restart) {
            return can_restart ? _("The screen locker stopped.\nPress Enter to start it again.")
                               : _("The screen locker stopped.");
        }

        private void show_prompt (bool can_restart) {
            hide_prompt ();
            string text = prompt_text (can_restart);
            int width, height;
            Marco.label_size (text, null, out width, out height);
            prompt = new Backend.PixelBuffer (server, width, height, 1);
            int stride;
            unowned uint8[] pixels = prompt.begin (out stride);
            if (pixels.length > 0) {
                Marco.label_render (text, null, width, height, pixels, stride);
            }
            prompt.set_accepts_input (false);
            prompt.commit ();
            if (prompt.is_ready ()) {
                place_prompt ();
            } else {
                prompt.ready.connect (place_prompt);
            }
        }

        private void place_prompt () {
            if (prompt != null && server.get_lock_state () == Backend.LockState.ABANDONED) {
                server.set_lock_prompt (prompt);
            }
        }

        private void hide_prompt () {
            if (prompt == null) {
                return;
            }
            prompt.ready.disconnect (place_prompt);
            server.set_lock_prompt (null);
            prompt = null;
        }

        private void stop_idle_timer () {
            if (idle_timer != 0) {
                GLib.Source.remove (idle_timer);
                idle_timer = 0;
            }
        }

        private void on_presence_status () {
            stop_idle_timer ();
            if (presence.status != Dbus.PresenceStatus.IDLE ||
                !screensaver_flag ("idle-activation-enabled") || !screensaver_flag ("lock-enabled")) {
                return;
            }
            uint minutes = (uint) int.max (0, screensaver.get_int ("lock-delay"));
            idle_timer = GLib.Timeout.add_seconds (minutes * 60 + 1, () => {
                idle_timer = 0;
                lock_on_idle.begin ();
                return GLib.Source.REMOVE;
            });
        }

        private async void lock_on_idle () {
            if (yield screensaver_running ()) {
                return;
            }
            yield lock_screen ();
        }
    }
}
