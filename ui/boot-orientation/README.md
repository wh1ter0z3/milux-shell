# Boot orientation

`milux-boot-orientation.service` (oneshot, before tinydm/greetd) reads the accelerometer once through
iio-sensor-proxy (`monitor-sensor`, first reading, ~0.3 s) and writes `/run/milux/sway-output.conf`
(`output DSI-1 transform 0|90|180|270`). The Sxmo sway config ends with
`include /run/milux/sway-output*.conf`, so the desktop starts in the orientation the tablet is held in.
Sxmo's autorotate takes over after login as before.

Install: `milux-boot-orientation` -> /usr/local/bin, the unit -> /etc/systemd/system, `systemctl enable`.
The U-Boot splash and the kernel console stay portrait (no sensor access that early).
