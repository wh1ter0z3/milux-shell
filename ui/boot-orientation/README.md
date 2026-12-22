# Boot orientation

`milux-boot-orientation.service` (oneshot, before tinydm/greetd) reads the accelerometer once through
iio-sensor-proxy (`monitor-sensor`, first reading, ~0.3 s) and writes `/run/milux/sway-output.conf`
(`output <panel> transform 0|90|180|270`; the panel is `MILUX_OUTPUT` from `/etc/milux-shell/device.conf`,
else the first connected DSI/eDP/LVDS connector, e.g. `DSI-1` on the Mi Pad 1). The Sxmo sway config ends with
`include /run/milux/sway-output*.conf`, so the desktop starts in the orientation the tablet is held in.
Sxmo's autorotate takes over after login as before.

Install: the milux-shell package puts `milux-boot-orientation` in /usr/libexec/milux-shell and the unit in
/usr/lib/systemd/system; `systemctl enable milux-boot-orientation` (milux-shell-setup --system does it).
The U-Boot splash and the kernel console stay portrait (no sensor access that early).
