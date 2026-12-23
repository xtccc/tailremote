# KDE Plasma Wayland host

Run the Linux host inside a logged-in KDE Wayland session. The viewer stays
in the browser. The host uses the RemoteDesktop and ScreenCast portals for
consent and input, PipeWire for video, and the existing hardware encoder.
When the GPU has no supported NVENC/VA-API encoder, a host built with
`x264` falls back to software H.264 encoding.
Hyprland sessions keep using the native backend.

## Build and run

In addition to the [Linux build dependencies](DEVELOPMENT.md), install
the development files for libsystemd and PipeWire. On Arch these come from
`systemd-libs` and `libpipewire`. Install `xdg-desktop-portal-kde` on
the host. Check that the session exports `XDG_CURRENT_DESKTOP=KDE` and
`WAYLAND_DISPLAY`. Run from the repository root.

```sh
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
ctest --test-dir linux/build --output-on-failure
linux/build/tailremote up --web-dir "$PWD/web"
```

The portal tests appear when both development packages are detected.
Use `-DTAILREMOTE_ENABLE_PORTAL=OFF` for a native-only build.
The packaged user unit supports both `plasma-workspace-wayland.target`
and `hyprland-session.target`. For a one-time test use the foreground
command above. For an installed host, enabling the unit starts it at login.

## Consent and limitations

1. Open the host URL from another device on the tailnet. The viewer requests
   screen sharing when connecting. The first request starts the KDE screen-sharing prompt. The viewer waits while the
   request is pending. Select a monitor and confirm access on the host.
2. The host requests keyboard and pointer access. If KDE issues a restore
   token, the host saves it under
   `$XDG_CONFIG_HOME/tailremote/portal-restore-token` (default
   `~/.config/tailremote/portal-restore-token`, mode 0600). Keep it private.
   Listing devices or opening the panel never requests screen sharing.
   The host releases access shortly after the last viewer disconnects.
   An abandoned connection attempt expires after 20 seconds of idle time.
3. After cancellation or revocation, restart the host to request access
   again. Status polling cannot reopen a rejected request.
4. Set output resolution and scaling before authorization. KWin can retain
   the original pointer bounds after a mode change. The host checks logical
   geometry through xdg-output before sending input and stops sharing if
   the monitor moves or changes size beyond a one-pixel rounding tolerance.
   Restart the host after changing the display layout.

Only existing monitors are supported. The viewer draws the pointer.
Virtual displays and switching to a baked-in cursor during a session are
unavailable on this backend.

## Remote unlock

On KDE with systemd-logind, the host detects when the current session is
locked (`LockedHint` on `org.freedesktop.login1`) and reports `locked` and
`remoteUnlock` in `/api/status`. The viewer shows a lock card asking for the
computer password. `POST /api/unlock` authenticates the password with the
desktop's PAM stack (`kde`), then calls logind `UnlockSession` for the
host's session; KScreenLocker honors the resulting `Unlock` signal and
releases the lock. Password attempts are rate-limited and never logged.
After an unlock, the host clears the portal session latch and establishes
ScreenCast again on the next `/api/screen-share` request, without a restart.
The service must not set `NoNewPrivileges=yes`, because PAM's `unix_chkpwd`
setuid helper cannot read the shadow entry when privilege gains are blocked.
Direct Network serves plain HTTP on the LAN; use Tailscale Serve HTTPS when
transmitting the computer password remotely.

## Manual checks

- Deny the prompt. Verify that neither display enumeration nor repeated
  browser refreshes cause new prompts. Restart, grant access and check
  that the viewer connects without refreshing.
- At 145% scale, click marked targets near each corner, each edge midpoint,
  and the center. Check dragging, scrolling, typing, modifier release and
  reconnecting to a static screen.
- Change the host scale mid-session. Verify that remote clicks stop,
  then restart the host and repeat the target test at the new scale.

## Attribution

The portal client, capture and input adapters, and PipeWire video consumer
are adapted from [haclark's Linux port](https://github.com/gooob5/tailremote/tree/ae5ad0c12dc182ce8e6cfe18b2b964153823d5b8),
including commits `51712b5`, `4f3fd3a` and `4e03c7e`. The adaptation retains
the project's [AGPL-3.0 license](../LICENSE). It limits backend selection
to KDE Wayland and adds consent handling, geometry checks and viewer retries.

## Automatic LAN media

Use the usual Tailscale Serve URL on and off the local network. Signaling
stays on Serve. For a known tailnet viewer the Linux host advertises private
IPv4 addresses on active physical network interfaces ahead of its Tailscale
address. Tailscale's current peer endpoint helps rank interfaces when possible.
The browser's ICE checks decide which route works. A relay or a missing
endpoint in Tailscale status alone cannot rule out a working LAN route.

WebRTC media and input remain encrypted. The session can use the LAN when
both devices can exchange UDP on the same subnet. Otherwise ICE can select
Tailscale. Explicit Direct Network mode is separate and stays off by default.
The viewer shows **LAN** in stream details when browser statistics expose
a selected private host candidate and the server reports a tailnet path.

### Restrictive firewalls

By default Linux picks ephemeral UDP ports. To limit inbound LAN media to a
small port range, choose unused ports outside the system's ephemeral range
and set the host environment before starting it. For example, run
`TAILREMOTE_UDP_PORT_RANGE=27490-27505 tailremote up` or add this drop-in
with `systemctl --user edit tailremote-host.service` and restart the service.

```ini
[Service]
Environment=TAILREMOTE_UDP_PORT_RANGE=27490-27505
```

Allow inbound UDP for this range only on the trusted LAN interface, ideally
from the viewer's reserved IPv4 address. For example, on a host using UFW
with a known viewer at `192.168.1.20` on `wlan0`, the rule would be
`sudo ufw allow in on wlan0 from 192.168.1.20 to any port 27490:27505 proto udp`.
Keep the existing Tailscale TCP and UDP rules. No LAN HTTP port or router
port forwarding is needed. If all ports in the range are busy the session
can still use an ephemeral port over Tailscale. Both bounds must be decimal
ports from 1024 through 65535, in ascending order or equal.

## Plasma tray and colors

The panel reads window, view, text and selection colors from KDE's
`kdeglobals` and follows changes while open. An explicit `--theme` takes
precedence. The host can run without Qt.

Build the optional tray with `-DTAILREMOTE_KDE_TRAY=ON` (Qt 6 Widgets,
Qt 6 DBus and KF6 StatusNotifierItem). On Arch run
`TAILREMOTE_KDE_TRAY=ON makepkg` in `linux/packaging/arch`. Install the
package, then add `/usr/bin/tailremote-tray` to Plasma Autostart or copy
`/usr/share/tailremote/tailremote-tray.desktop` to
`~/.config/autostart/`. Click TailRemote to show or hide the device list.
Closing the panel or quitting the tray leaves the host running. While sharing,
TailRemote moves into Plasma’s tray overflow so the system Remote Control
indicator stays visible. Its End action revokes the session. TailRemote
returns to the panel when sharing stops. This uses Plasma’s default
automatic visibility setting for the TailRemote item.
