/*
 * Copyright 2026 Kerem Soke
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * org.freedesktop.a11y.KeyboardMonitor, as GNOME's mutter offers it: on
 * Wayland, Orca (libatspi's a11y manager device) sees keys and takes its own
 * commands through it. It hands every keystroke to its client, so it answers
 * only the screen reader: a caller that owns org.gnome.Orca.KeyboardMonitor
 * while the screen reader is turned on (screen-reader-enabled, or Orca as
 * MATE's visual assistive technology at startup). As in mutter and KWin, the
 * bus name is the screen reader's identity: Orca renames its process to
 * "orca" when it starts, so its command line names neither its path nor its
 * interpreter. The setting is no barrier for a program of the session,
 * which can turn it on: screen-reader-enabled, turned on through the
 * settings service, starts the screen reader, which the user can notice;
 * the at-visual settings start nothing before the next login, so that way
 * is not noticeable. Without the check, any program that takes the free
 * name would read every key on a computer whose user does not use a screen
 * reader.
 * A client that no longer owns the name, or whose screen reader is turned
 * off, loses its watch and grabs.
 *
 * A key the monitor takes never reaches a client, so no client repeats it;
 * the seat repeats it instead (PoloBackendKeyEvent.repeated), and the
 * monitor sends each repeat as another press, as mutter and KWin do. The
 * repeat stops when the reader no longer takes the key.
 */

namespace Polo.Dbus {
    public class KeyboardMonitor : GLib.Object {
        public const string NAME = "org.freedesktop.a11y.Manager";
        public const string PATH = "/org/freedesktop/a11y/Manager";
        public const string INTERFACE = "org.freedesktop.a11y.KeyboardMonitor";
        private const string RESOURCE = "/org/mate/polo/dbus/org.freedesktop.a11y.KeyboardMonitor.xml";
        public const string SCREEN_READER_NAME = "org.gnome.Orca.KeyboardMonitor";
        private const string GNOME_A11Y = "org.gnome.desktop.a11y.applications";
        private const string MATE_AT_VISUAL = "org.mate.applications-at-visual";
        private const string NOT_READER = "only the screen reader may watch the keyboard";
        private const string READER_OFF =
            "the screen reader is turned off (org.gnome.desktop.a11y.applications screen-reader-enabled)";
        private const int64 DOUBLE_PRESS_MS = 500;
        /* Orca 50.3 sends 464 keystrokes (libatspi adds each with Num Lock, Caps Lock and both). */
        private const uint MAX_GRABS = 4096;

        private class Keystroke {
            public uint32 keysym;
            public uint32 modifiers;
        }

        private class Client {
            public string sender;
            public bool grabbed = false;
            public bool watching = false;
            public uint32[] modifiers = {};
            public Keystroke[] keystrokes = {};
            public uint watch = 0;
            public uint32 held_modifier = 0;
            public uint held_keycode = 0;
            public bool used_while_held = false;
            public uint32 lone_keysym = 0;
            public int64 lone_released_ms = 0;
        }

        private GLib.DBusConnection connection;
        private Registration? exported = null;
        private uint owner = 0;
        private uint reader_watch = 0;
        /* The settings screen_reader_on () reads, kept so that their changes are heard. */
        private GLib.Settings[] reader_switches = {};
        private GLib.HashTable<string, Client> clients =
            new GLib.HashTable<string, Client> (GLib.str_hash, GLib.str_equal);
        private GLib.HashTable<uint, Backend.FilterResult> consumed =
            new GLib.HashTable<uint, Backend.FilterResult> (GLib.direct_hash, GLib.direct_equal);
        private GLib.HashTable<string, bool> refused = new GLib.HashTable<string, bool> (GLib.str_hash,
                                                                                          GLib.str_equal);

        /*
         * A screen reader started while the setting is off was refused: its user should hear why. Emitted
         * NOTICE_DELAY_SECONDS after the refusal, while the setting is still off, and at most once per
         * NOTICE_INTERVAL_SECONDS, as any program can take the reader's name and be refused.
         */
        public signal void refused_while_off ();
        private const uint NOTICE_DELAY_SECONDS = 3;
        private const int64 NOTICE_INTERVAL_SECONDS = 300;
        private uint notice_timer = 0;
        private int64 last_notice_us = 0;
        /* The last press filter_locked () kept from the lock screen. */
        private uint32 locked_lone = 0;
        private int64 locked_lone_ms = 0;

        public KeyboardMonitor (GLib.DBusConnection connection) {
            this.connection = connection;
        }

        public void export () throws GLib.Error {
            exported = new Registration (connection, PATH, Registration.load (RESOURCE, INTERFACE), on_method);
            owner = GLib.Bus.own_name_on_connection (connection, NAME, GLib.BusNameOwnerFlags.DO_NOT_QUEUE);
            reader_watch = GLib.Bus.watch_name_on_connection (connection, SCREEN_READER_NAME,
                                                              GLib.BusNameWatcherFlags.NONE,
                                                              (c, name, name_owner) => keep_only (name_owner),
                                                              (c, name) => keep_only (null));
            watch_switch (GNOME_A11Y, { "screen-reader-enabled" });
            watch_switch (MATE_AT_VISUAL, { "startup", "exec" });
        }

        private void watch_switch (string id, string[] keys) {
            var source = GLib.SettingsSchemaSource.get_default ();
            var schema = source != null ? source.lookup (id, true) : null;
            if (schema == null) {
                return;
            }
            foreach (unowned string key in keys) {
                if (!schema.has_key (key)) {
                    return;
                }
            }
            var settings = new GLib.Settings.full (schema, null, null);
            settings.changed.connect (on_switched);
            /* GSettings reports changes only of keys read while a handler is connected. */
            foreach (unowned string key in keys) {
                settings.get_value (key);
            }
            reader_switches += settings;
        }

        /* Turned off, the screen reader loses its watch and grabs at once, not at its next call. */
        private void on_switched (GLib.Settings settings, string key) {
            if (clients.size () == 0 || screen_reader_on ()) {
                return;
            }
            Logging.scope (LogDomain.POLO).info ("the screen reader was turned off: revoking its keyboard access");
            keep_only (null);
        }

        public void unexport () {
            if (notice_timer != 0) {
                GLib.Source.remove (notice_timer);
                notice_timer = 0;
            }
            foreach (var settings in reader_switches) {
                settings.changed.disconnect (on_switched);
            }
            reader_switches = {};
            if (reader_watch != 0) {
                GLib.Bus.unwatch_name (reader_watch);
                reader_watch = 0;
            }
            foreach (var client in clients.get_values ()) {
                if (client.watch != 0) {
                    GLib.Bus.unwatch_name (client.watch);
                }
            }
            clients.remove_all ();
            if (owner != 0) {
                GLib.Bus.unown_name (owner);
                owner = 0;
            }
            if (exported != null) {
                exported.unregister ();
                exported = null;
            }
        }

        /* ---- Who may ask ------------------------------------------------- */

        private static bool screen_reader_on () {
            var source = GLib.SettingsSchemaSource.get_default ();
            if (source == null) {
                return false;
            }
            var gnome = source.lookup (GNOME_A11Y, true);
            if (gnome != null && gnome.has_key ("screen-reader-enabled") &&
                new GLib.Settings.full (gnome, null, null).get_boolean ("screen-reader-enabled")) {
                return true;
            }
            var mate = source.lookup (MATE_AT_VISUAL, true);
            if (mate != null && mate.has_key ("startup") && mate.has_key ("exec")) {
                var settings = new GLib.Settings.full (mate, null, null);
                var exec = settings.get_string ("exec").strip ();
                return settings.get_boolean ("startup") && exec != "" &&
                       GLib.Path.get_basename (exec.split (" ")[0]) == "orca";
            }
            return false;
        }

        /* Why @sender may not use the monitor, or null when it may. */
        private async string? refusal (string sender) {
            try {
                var reply = yield connection.call ("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                   "org.freedesktop.DBus", "GetNameOwner",
                                                   new GLib.Variant ("(s)", SCREEN_READER_NAME),
                                                   new GLib.VariantType ("(s)"), GLib.DBusCallFlags.NONE, 2000,
                                                   null);
                string name_owner;
                reply.get ("(s)", out name_owner);
                if (name_owner != sender) {
                    return NOT_READER;
                }
                return screen_reader_on () ? null : READER_OFF;
            } catch (GLib.Error e) {
                return NOT_READER;
            }
        }

        private void notice_refused () {
            if (exported == null || notice_timer != 0 ||
                (last_notice_us != 0 &&
                 GLib.get_monotonic_time () - last_notice_us < NOTICE_INTERVAL_SECONDS * 1000000)) {
                return;
            }
            /* The refusal comes while the reader starts: give it time to listen. */
            notice_timer = GLib.Timeout.add_seconds (NOTICE_DELAY_SECONDS, () => {
                notice_timer = 0;
                if (!screen_reader_on ()) {
                    last_notice_us = GLib.get_monotonic_time ();
                    refused_while_off ();
                }
                return GLib.Source.REMOVE;
            });
        }

        /* ---- Requests ---------------------------------------------------- */

        private void on_method (string sender, string method, GLib.Variant parameters,
                                owned GLib.DBusMethodInvocation invocation) {
            handle.begin (sender, method, parameters, (owned) invocation);
        }

        private async void handle (string sender, string method, GLib.Variant parameters,
                                   owned GLib.DBusMethodInvocation invocation) {
            var why = yield refusal (sender);
            /* A call answered after unexport () must not leave a client behind. */
            if (why == null && exported == null) {
                why = NOT_READER;
            }
            if (why != null) {
                /* Once per caller and reason. */
                var seen = sender + " " + why;
                if (!refused.contains (seen)) {
                    if (refused.size () >= 256) {
                        refused.remove_all ();
                    }
                    refused.insert (seen, true);
                    /* A screen reader started by hand gets no keys: say why where its user can look. The
                     * error names the setting to turn on; MATE's at-visual setting would admit it too. Calls
                     * of a reader that lost the keyboard as the setting was turned off are no news. */
                    if (why == READER_OFF && method == "WatchKeyboard") {
                        Logging.scope (LogDomain.POLO).warning ("refused the keyboard monitor to %s: %s", sender, why);
                    } else {
                        Logging.scope (LogDomain.POLO).info ("refused the keyboard monitor to %s: %s", sender, why);
                    }
                }
                /* Should a change of the setting have gone unreported, a refusal still ends every watch. */
                if (clients.size () > 0 && !screen_reader_on ()) {
                    keep_only (null);
                }
                /* libatspi calls WatchKeyboard once, when the reader starts. */
                if (why == READER_OFF && method == "WatchKeyboard") {
                    notice_refused ();
                }
                invocation.return_dbus_error ("org.freedesktop.DBus.Error.AccessDenied", why);
                return;
            }
            var client = client_for (sender);
            switch (method) {
                /* A lone modifier press before or during a full grab is not the first of a double press. */
                case "GrabKeyboard":
                    client.grabbed = true;
                    client.lone_keysym = 0;
                    break;
                case "UngrabKeyboard":
                    client.grabbed = false;
                    client.lone_keysym = 0;
                    break;
                case "WatchKeyboard":
                    client.watching = true;
                    break;
                case "UnwatchKeyboard":
                    client.watching = false;
                    break;
                case "SetKeyGrabs":
                    set_key_grabs (client, parameters);
                    break;
                default:
                    invocation.return_dbus_error ("org.freedesktop.DBus.Error.UnknownMethod", method);
                    return;
            }
            invocation.return_value (null);
        }

        private Client client_for (string sender) {
            var client = clients.lookup (sender);
            if (client != null) {
                return client;
            }
            client = new Client ();
            client.sender = sender;
            clients.insert (sender, client);
            client.watch = GLib.Bus.watch_name_on_connection (connection, sender, GLib.BusNameWatcherFlags.NONE,
                                                              null, on_vanished);
            Logging.scope (LogDomain.POLO).info ("the screen reader (%s) uses the keyboard monitor", sender);
            return client;
        }

        /* The screen reader's name moved to @name_owner, or is gone. */
        private void keep_only (string? name_owner) {
            string[] others = {};
            foreach (unowned string sender in clients.get_keys ()) {
                if (sender != name_owner) {
                    others += sender;
                }
            }
            foreach (unowned string sender in others) {
                on_vanished (connection, sender);
            }
        }

        private void on_vanished (GLib.DBusConnection connection, string name) {
            var client = clients.lookup (name);
            if (client == null) {
                return;
            }
            if (client.watch != 0) {
                GLib.Bus.unwatch_name (client.watch);
            }
            clients.remove (name);
            Logging.scope (LogDomain.POLO).info ("the screen reader (%s) left the keyboard monitor", name);
        }

        private void set_key_grabs (Client client, GLib.Variant parameters) {
            var modifiers = parameters.get_child_value (0);
            var keystrokes = parameters.get_child_value (1);
            client.modifiers = {};
            client.keystrokes = {};
            for (size_t i = 0; i < modifiers.n_children () && i < MAX_GRABS; i++) {
                client.modifiers += modifiers.get_child_value (i).get_uint32 ();
            }
            for (size_t i = 0; i < keystrokes.n_children () && i < MAX_GRABS; i++) {
                uint32 keysym, mask;
                keystrokes.get_child_value (i).get ("(uu)", out keysym, out mask);
                client.keystrokes += new Keystroke () { keysym = keysym, modifiers = mask };
            }
            /* Orca 52 sends new grabs when it changes mode, often while its modifier is still held. */
            if (!has (client.modifiers, client.held_modifier)) {
                client.held_modifier = 0;
            }
            if (modifiers.n_children () > MAX_GRABS || keystrokes.n_children () > MAX_GRABS) {
                Logging.scope (LogDomain.POLO).warning (
                    "the screen reader (%s) grabs more than %u keys; the rest are ignored", client.sender, MAX_GRABS);
            }
        }

        /* ---- Keys -------------------------------------------------------- */

        private static bool has (uint32[] keysyms, uint32 keysym) {
            foreach (var k in keysyms) {
                if (k == keysym) {
                    return true;
                }
            }
            return false;
        }

        /* The modifier bookkeeping runs under a full grab too: Orca enters learn mode on Orca+H and the
         * modifier's release comes while the grab is on. */
        private static bool grabs (Client client, Backend.KeyEvent event, int64 now_ms) {
            uint32 keysym = event.keysym;
            /* The held modifier's release is known by its key: Num Lock or the layout can change its keysym. */
            if (!event.pressed && client.held_modifier != 0 && event.keycode == client.held_keycode) {
                if (!client.used_while_held) {
                    client.lone_keysym = client.held_modifier;
                    client.lone_released_ms = now_ms;
                }
                client.held_modifier = 0;
                return true;
            }
            if (has (client.modifiers, keysym)) {
                if (event.pressed) {
                    bool second = client.lone_keysym == keysym && now_ms - client.lone_released_ms < DOUBLE_PRESS_MS;
                    client.lone_keysym = 0;
                    if (second) {
                        return client.grabbed;
                    }
                    client.held_modifier = keysym;
                    client.held_keycode = event.keycode;
                    client.used_while_held = false;
                    return true;
                }
                return client.grabbed;
            }
            if (client.held_modifier != 0) {
                client.used_while_held = true;
                return true;
            }
            if (client.grabbed) {
                return true;
            }
            uint32 state = (uint32) event.modifiers;
            foreach (var stroke in client.keystrokes) {
                if (stroke.keysym == keysym && stroke.modifiers == state) {
                    return true;
                }
            }
            return false;
        }

        /* A repeat changes no modifier bookkeeping and no press record. */
        private static bool grabs_repeat (Client client, Backend.KeyEvent event) {
            if (client.grabbed || client.held_modifier != 0) {
                return true;
            }
            foreach (var stroke in client.keystrokes) {
                if (stroke.keysym == event.keysym && stroke.modifiers == (uint32) event.modifiers) {
                    return true;
                }
            }
            return false;
        }

        public Backend.FilterResult filter (Backend.KeyEvent event) {
            if (event.locked) {
                return filter_locked (event);
            }
            if (event.repeated) {
                return filter_repeat (event);
            }
            if (clients.size () == 0) {
                if (event.pressed) {
                    consumed.remove (event.keycode);
                    return Backend.FilterResult.PASS;
                }
                return released (event.keycode);
            }
            int64 now_ms = GLib.get_monotonic_time () / 1000;
            /* libatspi ends its Orca modifier state only on the modifier's keysym, so the release of a held
             * modifier carries the keysym of its press. */
            var told = event;
            if (!event.pressed) {
                foreach (var client in clients.get_values ()) {
                    if (client.held_modifier != 0 && event.keycode == client.held_keycode) {
                        told.keysym = client.held_modifier;
                        break;
                    }
                }
            }
            bool take = false;
            bool modifier = false;
            var tell = new GLib.GenericArray<Client> ();
            foreach (var client in clients.get_values ()) {
                bool grabbed = grabs (client, event, now_ms);
                take |= grabbed;
                modifier |= has (client.modifiers, event.keysym);
                if (grabbed || client.watching) {
                    tell.add (client);
                }
            }
            /* "normal key event handling is suppressed, including state changes for toggles like Caps Lock" */
            var result = !take ? Backend.FilterResult.PASS
                       : modifier ? Backend.FilterResult.CONSUME_STATE
                                  : Backend.FilterResult.CONSUME_REPEAT;
            if (event.pressed && take) {
                consumed.insert (event.keycode, result);
            } else if (event.pressed) {
                /* The last release of this key never reached the monitor. */
                consumed.remove (event.keycode);
            } else {
                result = released (event.keycode);
            }
            emit (tell, told);
            return result;
        }

        /*
         * While locked, keys other than media keys go to the lock screen and not through here, but a press
         * of a modifier the reader registered (the seat asks only for Caps Lock, Insert and KP_Insert) is
         * kept from the lock screen, Caps Lock without locking, so that a reflexive reader command neither
         * types into the password field nor changes the password typed next. A second press within
         * DOUBLE_PRESS_MS of the first passes, so that Caps Lock can still be locked. Unlike outside the lock
         * this is measured from press to press, and keys between are not seen here: two reader commands
         * within DOUBLE_PRESS_MS also lock Caps Lock. Nothing about these presses is sent to any client.
         */
        private Backend.FilterResult filter_locked (Backend.KeyEvent event) {
            bool registered = false;
            foreach (var client in clients.get_values ()) {
                registered |= has (client.modifiers, event.keysym);
            }
            if (!registered) {
                return Backend.FilterResult.PASS;
            }
            int64 now_ms = GLib.get_monotonic_time () / 1000;
            bool second = locked_lone == event.keysym && now_ms - locked_lone_ms < DOUBLE_PRESS_MS;
            locked_lone = second ? 0 : event.keysym;
            locked_lone_ms = now_ms;
            return second ? Backend.FilterResult.PASS : Backend.FilterResult.CONSUME_STATE;
        }

        /* The seat repeats a key while it is held after the press got CONSUME_REPEAT. */
        private Backend.FilterResult filter_repeat (Backend.KeyEvent event) {
            if (!consumed.contains (event.keycode) ||
                consumed.lookup (event.keycode) != Backend.FilterResult.CONSUME_REPEAT) {
                return Backend.FilterResult.PASS;
            }
            bool take = false;
            var tell = new GLib.GenericArray<Client> ();
            foreach (var client in clients.get_values ()) {
                bool grabbed = !has (client.modifiers, event.keysym) && grabs_repeat (client, event);
                take |= grabbed;
                if (grabbed || client.watching) {
                    tell.add (client);
                }
            }
            if (!take) {
                return Backend.FilterResult.PASS;
            }
            emit (tell, event);
            return Backend.FilterResult.CONSUME_REPEAT;
        }

        private void emit (GLib.GenericArray<Client> tell, Backend.KeyEvent event) {
            var signal = new GLib.Variant ("(buuuq)", !event.pressed, (uint32) event.modifiers, event.keysym,
                                          Backend.keysym_to_unicode (event.keysym), (uint16) (event.keycode + 8));
            foreach (var client in tell) {
                try {
                    connection.emit_signal (client.sender, PATH, INTERFACE, "KeyEvent", signal);
                } catch (GLib.Error e) {
                    Logging.scope (LogDomain.POLO).debug ("KeyEvent to %s: %s", client.sender, e.message);
                }
            }
        }

        /* A release is taken if its press was, whatever the grabs are now, so that the XKB state and the
         * window both see whole presses. Which readers hear it follows the grabs now, as in mutter. */
        private Backend.FilterResult released (uint keycode) {
            if (!consumed.contains (keycode)) {
                return Backend.FilterResult.PASS;
            }
            var result = consumed.lookup (keycode);
            consumed.remove (keycode);
            return result;
        }
    }
}
