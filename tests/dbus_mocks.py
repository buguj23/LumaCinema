#!/usr/bin/env python3
"""Lightweight D-Bus mock daemon & MPRIS2 assertion helpers for LumaCinema headless CI.

Runs inside an isolated `dbus-run-session` using GLib/Gio (`python3-gi` / `python3-gobject`).
Provides realistic mock implementations of:
  - org.freedesktop.ReserveDevice1.Audio0  (ALSA exclusive device reservation handshake)
  - org.freedesktop.ScreenSaver            (Desktop idle-inhibit / uninhibit tracking)
  - org.freedesktop.portal.Desktop         (Inhibit, OpenURI, Background, GlobalShortcuts, Secret)

Also provides client-side MPRIS2 inspection & assertion helpers for verifying primary and
multi-instance (`--new-instance`) `org.mpris.MediaPlayer2.LumaCinema*` registrations.
"""

from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

try:
    import gi

    gi.require_version("Gio", "2.0")
    gi.require_version("GLib", "2.0")
    from gi.repository import Gio, GLib
    try:
        gi.require_version("GLibUnix", "2.0")
        from gi.repository import GLibUnix
    except Exception:
        GLibUnix = None  # type: ignore[assignment]

    HAS_GIO = True
except Exception:
    HAS_GIO = False
    Gio = None  # type: ignore[assignment]
    GLib = None  # type: ignore[assignment]
    GLibUnix = None  # type: ignore[assignment]


RESERVE_DEVICE_XML = """
<node>
  <interface name="org.freedesktop.ReserveDevice1">
    <method name="RequestRelease">
      <arg name="priority" type="i" direction="in"/>
      <arg name="result" type="b" direction="out"/>
    </method>
    <property name="Priority" type="i" access="read"/>
    <property name="ApplicationName" type="s" access="read"/>
    <property name="ApplicationDeviceName" type="s" access="read"/>
  </interface>
</node>
"""

SCREENSAVER_XML = """
<node>
  <interface name="org.freedesktop.ScreenSaver">
    <method name="Inhibit">
      <arg name="application_name" type="s" direction="in"/>
      <arg name="reason_for_inhibit" type="s" direction="in"/>
      <arg name="cookie" type="u" direction="out"/>
    </method>
    <method name="UnInhibit">
      <arg name="cookie" type="u" direction="in"/>
    </method>
  </interface>
</node>
"""

PORTAL_DESKTOP_XML = """
<node>
  <interface name="org.freedesktop.portal.Inhibit">
    <method name="Inhibit">
      <arg name="window" type="s" direction="in"/>
      <arg name="flags" type="u" direction="in"/>
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <property name="version" type="u" access="read"/>
  </interface>
  <interface name="org.freedesktop.portal.OpenURI">
    <method name="OpenFile">
      <arg name="parent_window" type="s" direction="in"/>
      <arg name="fd" type="h" direction="in"/>
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <method name="OpenDirectory">
      <arg name="parent_window" type="s" direction="in"/>
      <arg name="fd" type="h" direction="in"/>
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <property name="version" type="u" access="read"/>
  </interface>
  <interface name="org.freedesktop.portal.Background">
    <method name="RequestBackground">
      <arg name="parent_window" type="s" direction="in"/>
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <method name="SetStatus">
      <arg name="options" type="a{sv}" direction="in"/>
    </method>
    <property name="version" type="u" access="read"/>
  </interface>
  <interface name="org.freedesktop.portal.GlobalShortcuts">
    <method name="CreateSession">
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <method name="BindShortcuts">
      <arg name="session_handle" type="o" direction="in"/>
      <arg name="shortcuts" type="a(sa{sv})" direction="in"/>
      <arg name="parent_window" type="s" direction="in"/>
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <property name="version" type="u" access="read"/>
  </interface>
  <interface name="org.freedesktop.portal.Secret">
    <method name="RetrieveSecret">
      <arg name="fd" type="h" direction="in"/>
      <arg name="options" type="a{sv}" direction="in"/>
      <arg name="handle" type="o" direction="out"/>
    </method>
    <property name="version" type="u" access="read"/>
  </interface>
</node>
"""

PORTAL_REQUEST_XML = """
<node>
  <interface name="org.freedesktop.portal.Request">
    <method name="Close"/>
    <signal name="Response">
      <arg name="response" type="u"/>
      <arg name="results" type="a{sv}"/>
    </signal>
  </interface>
</node>
"""


class MockDBusDaemon:
    def __init__(
        self,
        state_file: Path | None = None,
        ready_file: Path | None = None,
        reserve_mode: str = "allow",
        reserve_priority: int = 0,
    ) -> None:
        if not HAS_GIO:
            raise RuntimeError("python3-gi / PyGObject (Gio/GLib) is required to host D-Bus mocks")
        self.state_file = state_file
        self.ready_file = ready_file
        self.reserve_mode = reserve_mode
        self.reserve_priority = reserve_priority
        self.conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.loop = GLib.MainLoop()
        self._reg_ids: list[int] = []
        self._own_ids: list[int] = []
        self._reserve_own_id: int | None = None
        self._next_cookie = 1
        self._next_req_id = 1
        self._active_request_regs: dict[str, int] = {}

        self.state: dict[str, Any] = {
            "ready": False,
            "reserveMode": reserve_mode,
            "reserveOwned": False,
            "reserveRequests": [],
            "screenSaverInhibits": [],
            "screenSaverActiveCookies": [],
            "portalInhibits": [],
            "portalActiveRequests": [],
            "portalCalls": [],
        }

    def _flush_state(self) -> None:
        if self.state_file is None:
            return
        self.state_file.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.state_file.with_suffix(self.state_file.suffix + ".tmp")
        tmp.write_text(json.dumps(self.state, indent=2) + "\n", encoding="utf-8")
        tmp.replace(self.state_file)

    def _register_request_object(self, handle: str, is_inhibit: bool = False) -> None:
        node = Gio.DBusNodeInfo.new_for_xml(PORTAL_REQUEST_XML)
        iface = node.interfaces[0]

        def on_call(_conn, _sender, obj_path, _iface_name, method_name, _params, invocation):
            if method_name == "Close":
                if obj_path in self.state["portalActiveRequests"]:
                    self.state["portalActiveRequests"].remove(obj_path)
                self._flush_state()
                invocation.return_value(None)
                reg_id = self._active_request_regs.pop(obj_path, None)
                if reg_id is not None:
                    self.conn.unregister_object(reg_id)

        reg_id = self.conn.register_object(handle, iface, on_call, None, None)
        self._active_request_regs[handle] = reg_id
        if is_inhibit:
            self.state["portalActiveRequests"].append(handle)
        self._flush_state()

    def _next_request_handle(self, sender: str, options: dict[str, Any]) -> str:
        raw_sender = (sender or "ci_mock").lstrip(":")
        safe_sender = "".join(ch if (ch.isalnum() or ch == "_") else "_" for ch in raw_sender)
        if not safe_sender:
            safe_sender = "ci_mock"
        token = str(options.get("handle_token") or f"luma_req_{self._next_req_id}")
        self._next_req_id += 1
        safe_token = "".join(ch if (ch.isalnum() or ch == "_") else "_" for ch in token)
        return f"/org/freedesktop/portal/desktop/request/{safe_sender}/{safe_token}"

    def _emit_portal_response(self, handle: str, code: int = 0, results: dict[str, Any] | None = None) -> None:
        self.conn.emit_signal(
            None,
            handle,
            "org.freedesktop.portal.Request",
            "Response",
            GLib.Variant("(ua{sv})", (code, results or {})),
        )

    def _on_reserve_call(self, _conn, sender, _path, _iface, method, params, invocation):
        if method == "RequestRelease":
            req_priority = int(params.unpack()[0])
            allowed = self.reserve_mode == "allow" and req_priority >= self.reserve_priority
            self.state["reserveRequests"].append(
                {"sender": sender, "priority": req_priority, "granted": allowed, "ts": time.time()}
            )
            if allowed and self._reserve_own_id is not None:
                Gio.bus_unown_name(self._reserve_own_id)
                self._reserve_own_id = None
                self.state["reserveOwned"] = False
            self._flush_state()
            invocation.return_value(GLib.Variant("(b)", (allowed,)))
            return
        invocation.return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", f"Unknown method {method}")

    def _on_reserve_get_prop(self, _conn, _sender, _path, _iface, prop):
        if prop == "Priority":
            return GLib.Variant("i", self.reserve_priority)
        if prop == "ApplicationName":
            return GLib.Variant("s", "LumaCinema-CI-MockAudioHolder")
        if prop == "ApplicationDeviceName":
            return GLib.Variant("s", "hw:0")
        return None

    def _on_screensaver_call(self, _conn, sender, path, _iface, method, params, invocation):
        if method == "Inhibit":
            app_name, reason = params.unpack()
            cookie = self._next_cookie
            self._next_cookie += 1
            self.state["screenSaverInhibits"].append(
                {"cookie": cookie, "sender": sender, "path": path, "app": app_name, "reason": reason, "ts": time.time()}
            )
            self.state["screenSaverActiveCookies"].append(cookie)
            self._flush_state()
            invocation.return_value(GLib.Variant("(u)", (cookie,)))
            return
        if method == "UnInhibit":
            (cookie,) = params.unpack()
            if cookie in self.state["screenSaverActiveCookies"]:
                self.state["screenSaverActiveCookies"].remove(cookie)
            self._flush_state()
            invocation.return_value(None)
            return
        invocation.return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", f"Unknown method {method}")

    def _on_portal_call(self, _conn, sender, _path, iface, method, params, invocation):
        unpacked = params.unpack()
        options = unpacked[-1] if unpacked and isinstance(unpacked[-1], dict) else {}
        self.state["portalCalls"].append(
            {"interface": iface, "method": method, "sender": sender, "ts": time.time()}
        )

        if iface == "org.freedesktop.portal.Inhibit" and method == "Inhibit":
            window, flags, opts = unpacked
            handle = self._next_request_handle(sender, opts)
            self._register_request_object(handle, is_inhibit=True)
            self.state["portalInhibits"].append(
                {"handle": handle, "window": window, "flags": int(flags), "reason": str(opts.get("reason", ""))}
            )
            self._flush_state()
            invocation.return_value(GLib.Variant("(o)", (handle,)))
            GLib.idle_add(lambda: (self._emit_portal_response(handle, 0, {}), False)[1])
            return

        if iface == "org.freedesktop.portal.Background" and method == "SetStatus":
            self._flush_state()
            invocation.return_value(None)
            return

        if iface == "org.freedesktop.portal.Secret" and method == "RetrieveSecret":
            handle = self._next_request_handle(sender, options)
            self._register_request_object(handle, is_inhibit=False)
            msg = invocation.get_message()
            fd_list = msg.get_unix_fd_list() if msg is not None else None
            if fd_list is not None and fd_list.get_length() > 0:
                fd_idx = int(unpacked[0])
                raw_fd = -1
                try:
                    raw_fd = fd_list.get(fd_idx)
                    os.write(raw_fd, b"LUMA_CI_MOCK_PORTAL_SECRET_KEY_0123456789ABCDEF0123456789ABCDEF!")
                except OSError:
                    pass
                finally:
                    if raw_fd >= 0:
                        try:
                            os.close(raw_fd)
                        except OSError:
                            pass
            del fd_list, msg
            self._flush_state()
            invocation.return_value(GLib.Variant("(o)", (handle,)))
            GLib.idle_add(lambda: (self._emit_portal_response(handle, 0, {}), False)[1])
            return

        if method in ("OpenFile", "OpenDirectory", "RequestBackground", "CreateSession", "BindShortcuts"):
            handle = self._next_request_handle(sender, options)
            self._register_request_object(handle, is_inhibit=False)
            self._flush_state()
            invocation.return_value(GLib.Variant("(o)", (handle,)))
            results: dict[str, Any] = {}
            if method == "CreateSession":
                results["session_handle"] = GLib.Variant("s", handle.replace("/request/", "/session/"))
            elif method == "RequestBackground":
                results["background"] = GLib.Variant("b", True)
                results["autostart"] = GLib.Variant("b", False)
            GLib.idle_add(lambda: (self._emit_portal_response(handle, 0, results), False)[1])
            return

        invocation.return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", f"Unknown {iface}.{method}")

    def _on_portal_get_prop(self, _conn, _sender, _path, iface, prop):
        if prop != "version":
            return None
        versions = {
            "org.freedesktop.portal.Inhibit": 3,
            "org.freedesktop.portal.OpenURI": 4,
            "org.freedesktop.portal.Background": 2,
            "org.freedesktop.portal.GlobalShortcuts": 1,
            "org.freedesktop.portal.Secret": 1,
        }
        return GLib.Variant("u", versions.get(iface, 1))

    def start(self) -> None:
        # 1. Register ReserveDevice1.Audio0
        res_node = Gio.DBusNodeInfo.new_for_xml(RESERVE_DEVICE_XML)
        self._reg_ids.append(
            self.conn.register_object(
                "/org/freedesktop/ReserveDevice1/Audio0",
                res_node.interfaces[0],
                self._on_reserve_call,
                self._on_reserve_get_prop,
                None,
            )
        )
        # 2. Register ScreenSaver on BOTH standard & legacy KDE path
        ss_node = Gio.DBusNodeInfo.new_for_xml(SCREENSAVER_XML)
        for path in ("/org/freedesktop/ScreenSaver", "/ScreenSaver"):
            self._reg_ids.append(
                self.conn.register_object(path, ss_node.interfaces[0], self._on_screensaver_call, None, None)
            )
        # 3. Register XDG Desktop Portal interfaces
        portal_node = Gio.DBusNodeInfo.new_for_xml(PORTAL_DESKTOP_XML)
        for iface in portal_node.interfaces:
            self._reg_ids.append(
                self.conn.register_object(
                    "/org/freedesktop/portal/desktop",
                    iface,
                    self._on_portal_call,
                    self._on_portal_get_prop,
                    None,
                )
            )

        owned_names: set[str] = set()
        expected = {"org.freedesktop.ScreenSaver", "org.freedesktop.portal.Desktop"}
        if self.reserve_mode != "disabled":
            expected.add("org.freedesktop.ReserveDevice1.Audio0")

        def on_acquired(_conn, name):
            owned_names.add(name)
            if name == "org.freedesktop.ReserveDevice1.Audio0":
                self.state["reserveOwned"] = True
            if expected.issubset(owned_names):
                self.state["ready"] = True
                self._flush_state()
                if self.ready_file is not None:
                    self.ready_file.parent.mkdir(parents=True, exist_ok=True)
                    self.ready_file.write_text("ready\n", encoding="utf-8")

        def on_lost(_conn, name):
            if name == "org.freedesktop.ReserveDevice1.Audio0":
                self.state["reserveOwned"] = False
                self._flush_state()

        flags = Gio.BusNameOwnerFlags.ALLOW_REPLACEMENT | Gio.BusNameOwnerFlags.REPLACE
        for bus_name in ("org.freedesktop.ScreenSaver", "org.freedesktop.portal.Desktop"):
            self._own_ids.append(
                Gio.bus_own_name_on_connection(self.conn, bus_name, flags, on_acquired, on_lost)
            )
        if self.reserve_mode != "disabled":
            self._reserve_own_id = Gio.bus_own_name_on_connection(
                self.conn,
                "org.freedesktop.ReserveDevice1.Audio0",
                Gio.BusNameOwnerFlags.ALLOW_REPLACEMENT,
                on_acquired,
                on_lost,
            )

    def run(self) -> None:
        self.start()
        if GLibUnix is not None and hasattr(GLibUnix, "signal_add"):
            GLibUnix.signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, lambda: (self.loop.quit(), False)[1])
            GLibUnix.signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, lambda: (self.loop.quit(), False)[1])
        else:
            GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, lambda: (self.loop.quit(), False)[1])
            GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, lambda: (self.loop.quit(), False)[1])
        self.loop.run()

    def stop(self) -> None:
        for oid in self._own_ids:
            Gio.bus_unown_name(oid)
        if self._reserve_own_id is not None:
            Gio.bus_unown_name(self._reserve_own_id)
        for rid in self._reg_ids:
            self.conn.unregister_object(rid)
        self.conn.flush_sync(None)


def list_mpris_buses(prefix: str = "org.mpris.MediaPlayer2.LumaCinema") -> list[str]:
    """Return all currently registered MPRIS2 bus names matching `prefix` on the session bus."""
    if HAS_GIO:
        conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        res = conn.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "ListNames",
            None,
            GLib.VariantType("(as)"),
            Gio.DBusCallFlags.NONE,
            3000,
            None,
        )
        names = list(res.unpack()[0])
    else:
        proc = subprocess.run(
            [
                "gdbus", "call", "--session",
                "--dest", "org.freedesktop.DBus",
                "--object-path", "/org/freedesktop/DBus",
                "--method", "org.freedesktop.DBus.ListNames",
            ],
            check=True,
            capture_output=True,
            text=True,
            timeout=5,
        )
        names = [tok.strip("'\" ,[]()") for tok in proc.stdout.split() if prefix in tok]
    return sorted(n for n in names if n == prefix or n.startswith(prefix + "."))


def inspect_mpris_player(bus_name: str) -> dict[str, Any]:
    """Query standard MPRIS2 Root + Player properties from `bus_name`."""
    if not HAS_GIO:
        raise RuntimeError("python3-gi required for inspect_mpris_player")
    conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)

    def get_all(iface: str) -> dict[str, Any]:
        res = conn.call_sync(
            bus_name,
            "/org/mpris/MediaPlayer2",
            "org.freedesktop.DBus.Properties",
            "GetAll",
            GLib.Variant("(s)", (iface,)),
            GLib.VariantType("(a{sv})"),
            Gio.DBusCallFlags.NONE,
            3000,
            None,
        )
        return dict(res.unpack()[0])

    return {
        "busName": bus_name,
        "root": get_all("org.mpris.MediaPlayer2"),
        "player": get_all("org.mpris.MediaPlayer2.Player"),
    }


def _run_self_test() -> int:
    """Verify ReserveDevice1, ScreenSaver, and Portal mocks work end-to-end on an isolated session bus."""
    if os.environ.get("LUMA_DBUS_MOCK_ISOLATED") != "1":
        env = dict(os.environ)
        env["LUMA_DBUS_MOCK_ISOLATED"] = "1"
        env.pop("DBUS_SESSION_BUS_ADDRESS", None)
        proc = subprocess.run(
            ["dbus-run-session", "--", sys.executable, str(Path(__file__).resolve()), "--self-test"],
            env=env,
            check=False,
        )
        return proc.returncode

    with tempfile.TemporaryDirectory(prefix="luma_dbus_mock_test_") as td:
        tmp = Path(td)
        state_file = tmp / "state.json"
        ready_file = tmp / "ready"
        daemon_proc = subprocess.Popen(
            [
                sys.executable,
                str(Path(__file__).resolve()),
                "--state-file",
                str(state_file),
                "--ready-file",
                str(ready_file),
                "--reserve-mode",
                "allow",
            ]
        )
        try:
            deadline = time.monotonic() + 5.0
            while not ready_file.exists() and time.monotonic() < deadline:
                assert daemon_proc.poll() is None, f"Mock daemon exited early ({daemon_proc.returncode})"
                time.sleep(0.05)
            assert ready_file.exists(), "Mock D-Bus daemon failed to become ready within 5s"

            conn = Gio.bus_get_sync(Gio.BusType.SESSION, None)

            # 1. ScreenSaver Inhibit -> UnInhibit
            cookie = conn.call_sync(
                "org.freedesktop.ScreenSaver",
                "/org/freedesktop/ScreenSaver",
                "org.freedesktop.ScreenSaver",
                "Inhibit",
                GLib.Variant("(ss)", ("LumaCinema", "Video playback")),
                GLib.VariantType("(u)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            ).unpack()[0]
            assert cookie >= 1
            conn.call_sync(
                "org.freedesktop.ScreenSaver",
                "/org/freedesktop/ScreenSaver",
                "org.freedesktop.ScreenSaver",
                "UnInhibit",
                GLib.Variant("(u)", (cookie,)),
                None,
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            )

            # 2. Portal Inhibit version & call (verify XDG spec sender-scoped request handle!)
            ver = conn.call_sync(
                "org.freedesktop.portal.Desktop",
                "/org/freedesktop/portal/desktop",
                "org.freedesktop.DBus.Properties",
                "Get",
                GLib.Variant("(ss)", ("org.freedesktop.portal.Inhibit", "version")),
                GLib.VariantType("(v)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            ).unpack()[0]
            assert ver == 3
            expected_sender = conn.get_unique_name().lstrip(":").replace(".", "_")
            expected_handle = f"/org/freedesktop/portal/desktop/request/{expected_sender}/ci_inhibit_tok"
            req_handle = conn.call_sync(
                "org.freedesktop.portal.Desktop",
                "/org/freedesktop/portal/desktop",
                "org.freedesktop.portal.Inhibit",
                "Inhibit",
                GLib.Variant(
                    "(sua{sv})",
                    ("", 8, {"reason": GLib.Variant("s", "CI test"), "handle_token": GLib.Variant("s", "ci_inhibit_tok")}),
                ),
                GLib.VariantType("(o)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            ).unpack()[0]
            assert req_handle == expected_handle, f"Expected XDG portal handle {expected_handle}, got {req_handle}"
            conn.call_sync(
                "org.freedesktop.portal.Desktop",
                req_handle,
                "org.freedesktop.portal.Request",
                "Close",
                None,
                None,
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            )

            # 2b. Portal Secret.RetrieveSecret: verify write + immediate FD close (EOF without hanging)
            r_fd, w_fd = os.pipe()
            try:
                fd_list = Gio.UnixFDList.new()
                fd_idx = fd_list.append(w_fd)
                os.close(w_fd)
                w_fd = -1
                sec_res, _out_fds = conn.call_with_unix_fd_list_sync(
                    "org.freedesktop.portal.Desktop",
                    "/org/freedesktop/portal/desktop",
                    "org.freedesktop.portal.Secret",
                    "RetrieveSecret",
                    GLib.Variant("(ha{sv})", (fd_idx, {"handle_token": GLib.Variant("s", "ci_secret_tok")})),
                    GLib.VariantType("(o)"),
                    Gio.DBusCallFlags.NONE,
                    3000,
                    fd_list,
                    None,
                )
                assert sec_res.unpack()[0] == f"/org/freedesktop/portal/desktop/request/{expected_sender}/ci_secret_tok"
                # Drop client-side UnixFDList so only the mock daemon could still hold w_fd
                del fd_list
                import select

                chunks: list[bytes] = []
                deadline = time.monotonic() + 3.0
                while True:
                    rem = max(0.0, deadline - time.monotonic())
                    rlist, _, _ = select.select([r_fd], [], [], rem)
                    assert rlist, "Timed out waiting for EOF on Portal Secret pipe (FD leak!)"
                    chunk = os.read(r_fd, 4096)
                    if not chunk:
                        break
                    chunks.append(chunk)
                secret_bytes = b"".join(chunks)
                assert len(secret_bytes) >= 32, f"Expected >=32 secret bytes, got {len(secret_bytes)}"
            finally:
                os.close(r_fd)
                if w_fd >= 0:
                    os.close(w_fd)

            # 3. ReserveDevice1 RequestRelease handshake
            granted = conn.call_sync(
                "org.freedesktop.ReserveDevice1.Audio0",
                "/org/freedesktop/ReserveDevice1/Audio0",
                "org.freedesktop.ReserveDevice1",
                "RequestRelease",
                GLib.Variant("(i)", (1000,)),
                GLib.VariantType("(b)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            ).unpack()[0]
            assert granted is True

            time.sleep(0.1)
            state = json.loads(state_file.read_text(encoding="utf-8"))
            assert state["ready"] is True
            assert state["screenSaverActiveCookies"] == []
            assert state["portalActiveRequests"] == []
            assert len(state["reserveRequests"]) == 1 and state["reserveRequests"][0]["granted"] is True
            print("[OK] D-Bus mocks self-test passed (ReserveDevice1, ScreenSaver, Portal Inhibit)")
            return 0
        finally:
            daemon_proc.terminate()
            daemon_proc.wait(timeout=5)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="LumaCinema headless CI D-Bus mock services.")
    parser.add_argument("--state-file", type=Path, default=None, help="JSON state audit log path")
    parser.add_argument("--ready-file", type=Path, default=None, help="Touch file once all bus names are owned")
    parser.add_argument(
        "--reserve-mode",
        choices=("allow", "deny", "disabled"),
        default="allow",
        help="Behavior for org.freedesktop.ReserveDevice1.Audio0",
    )
    parser.add_argument("--reserve-priority", type=int, default=0)
    parser.add_argument("--check-mpris", action="store_true", help="List and inspect active LumaCinema MPRIS2 buses")
    parser.add_argument("--self-test", action="store_true", help="Run built-in mock verification under dbus-run-session")
    args = parser.parse_args(argv)

    if args.self_test:
        return _run_self_test()

    if args.check_mpris:
        buses = list_mpris_buses()
        out = [inspect_mpris_player(b) for b in buses] if HAS_GIO else [{"busName": b} for b in buses]
        print(json.dumps(out, indent=2, default=str))
        return 0 if buses else 1

    daemon = MockDBusDaemon(
        state_file=args.state_file,
        ready_file=args.ready_file,
        reserve_mode=args.reserve_mode,
        reserve_priority=args.reserve_priority,
    )
    try:
        daemon.run()
    finally:
        daemon.stop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
