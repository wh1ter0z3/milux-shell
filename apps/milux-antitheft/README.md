# milux-antitheft

Anti-theft pieces for MiLux on the Xiaomi Mi Pad 1 (Wi-Fi only, no GPS, BCM4354 Bluetooth on UART). Everything
is **off by default**; nothing is sent anywhere until the owner sets it up.

| Part | What | State |
|---|---|---|
| `milux-findmy` | Apple Find My (OpenHaystack) beacon on the Bluetooth controller | works (advertising verified on the controller); not yet seen by an iPhone |
| Find My standby | sleep with only the Bluetooth controller advertising, in place of power-off | design + test tool (`milux-findmy standby-hold`); suspend test pending |
| `milux-lostmode` | lost mode while online: signed command, lock, encrypted location report | implemented + crypto round trip tested; needs a channel the owner sets up |
| remote wipe | | plan only (below), on purpose |
| sound alert | | design only (below); not implemented, not tested |

## 1. Find My beacon (`milux-findmy`)

### How it works

OpenHaystack (TU Darmstadt SEEMOO, 2021) showed that Apple's offline-finding network accepts reports for any
P-224 public key: iPhones that hear an "offline finding" advertisement encrypt their own GPS position to the key in
it and upload it to Apple. Only the private key's holder can decrypt. macless-haystack (dchristl) does the owner
side without a Mac.

- **Keys:** N independent SECP224R1 key pairs, generated on the tablet on first `enable` (default 12, rotating
  every 120 min by wall clock; `--keys N --period MIN`). Stored in `/var/lib/milux-findmy/keys.json`, root 0600.
  Advertised key = the 28-byte public X coordinate; Apple's lookup id = base64(SHA-256(advertised key)).
  Keys whose hash has `/` in its first 7 characters are skipped (same rule as macless-haystack's
  `generate_keys.py`). This is not Apple's AirTag key derivation: the owner simply queries all N keys.
- **Advertisement** (OpenHaystack format, legacy ADV_NONCONN_IND every 2 s, all three channels):
  random static address = key[0..5] with the top two bits set;
  data `1e ff 4c 00 12 19 00 <key[6..27]> <key[0] >> 6> 00` (31 bytes, Apple manufacturer data, type 0x12
  offline finding, status 0, hint 0).
- **Coexistence:** programmed over a raw HCI socket with own-address-type *random*. OpenHaystack's Linux script
  rewrites the controller's *public* address with a Broadcom vendor command instead; that would break pairings,
  so it is not used. Pairing headphones, BR/EDR audio and LE scanning keep working; the kernel defers its own
  random-address changes while this advertisement runs (`hci_set_random_addr_sync`), so an active scan reuses the
  beacon address. If BlueZ itself starts an LE advertisement the two fight for the one legacy advertising set; the
  service re-applies every 5 min (nothing in MiLux advertises today). The FM part of the chip is not touched.
- **Service** `milux-findmy.service` (`milux-findmy run`): re-applies on Bluetooth power-on (mgmt New Settings
  event), on controller re-add, after resume (the kernel pauses advertising on suspend and does not restore one it
  did not create) and at key rotation. Bluetooth off / airplane mode stops the beacon, as it should.
- Commands: `enable`, `disable`, `status`, `export [FILE]`, `forget`, `apply`, `stop`, `standby-hold`.

### What the owner needs to read the location (no Mac)

1. Once, on the tablet: `sudo milux-findmy enable`, then `sudo milux-findmy export /root/findmy.json`, copy the
   file to the owner's laptop/phone **over SSH**, delete it on the tablet (it holds the private keys).
2. An **Apple ID with two-factor authentication** (trusted device or SMS for the code). A separate Apple ID made
   for this is advisable (see risks). The macless-haystack README says a real or virtual Mac *may* be needed
   during registration of the account (VERIFY with the account you use).
3. The **macless-haystack endpoint** (Docker, x86_64; downloads Apple's proprietary CoreADI library from iTunes
   on first start, which means accepting Apple's licence):
   `docker run -it --restart unless-stopped --name macless-haystack -p 6176:6176 --volume mh_data:/app/endpoint/data christld/macless-haystack`
   First start asks for Apple ID, password and the 2FA code; it then keeps `auth_adi.json` in the volume. Run it
   on the laptop when needed (or a server you control; keep port 6176 private or behind HTTPS + authentication,
   as its docs say). No separate Anisette server is needed any more.
4. The **frontend**: the Android app or the web page `https://dchristl.github.io/macless-haystack/`; set the
   endpoint URL, import `findmy.json`. Apple keeps reports for about 7 days. (Where the private keys are stored
   and decrypted inside the frontend: VERIFY before using the hosted page; a local build avoids trusting it.)

### Privacy and risks (read before enabling)

- **Locations are end-to-end encrypted** to the tablet's keys: Apple and the endpoint see only ciphertext, the
  hashed key ids and *when* they were queried, from which Apple ID and IP address. That links the Apple ID to
  "this tablet's beacon".
- **The beacon is visible to anyone with a BLE scanner.** With one key the address is static, so the tablet (and
  its carrier) can be followed by any scanner; rotation (the default 12 keys / 2 h) limits that, but the same
  12 addresses repeat daily. AirTags rotate every 15 min with derived keys.
- **Anti-stalking alerts:** iPhones and Android phones may show "unknown tracker travelling with you" to people
  who carry or travel with the tablet (a family member, a colleague, the thief). Expected, not a bug (VERIFY how
  current iOS treats OpenHaystack beacons).
- **Terms of service:** using Apple's network with a non-Apple device and a reverse-engineered protocol is not
  allowed by Apple; the Apple ID can be locked. Use a separate account.
- Turning Bluetooth off, a flat battery or a real power-off end the beacon. The user's hidden card tracker covers
  those.

### Settings (not done here)

Toggle under **Settings > Security & privacy**: "Find My beacon" (calls `milux-findmy enable|disable`; needs a
privileged helper such as a polkit rule or a socket-activated helper like `milux-pinctl`), a line with the status
(`milux-findmy status`), an "Export keys" button that only explains the SSH export (never shows keys on screen),
and the privacy text above in short.

## 2. Find My standby (design + feasibility)

Goal: "Power off" offers "Find My standby": screen, Wi-Fi, CPU and GPU sleep (LP1 today, LP0 when it is
reliable), only the Bluetooth controller keeps advertising on its own. "Power off completely" stays.

Findings (kernel 7.3, `net/bluetooth/hci_sync.c`, `hci_core.c`, `drivers/bluetooth/hci_bcm.c`, mocha DT):

- **BlueZ-owned controller: advertising stops on suspend.** `hci_suspend_notifier` (PM_SUSPEND_PREPARE) ->
  `hci_suspend_sync` -> `hci_pause_advertising_sync` disables advertising whenever `HCI_LE_ADV` is set, and the
  kernel sets that flag from the command-complete event even for a raw-socket enable. On resume only kernel-owned
  instances come back (milux-findmy re-applies itself after resume). There is no runtime switch to keep it.
- **HCI user channel: the notifier does nothing** (`if HCI_USER_CHANNEL: return NOTIFY_DONE`), and opening the
  user channel skips `hci_init_sync` (no reset). So standby can stop bluetoothd, take the controller over the user
  channel, program the advertisement and suspend. `milux-findmy standby-hold` does exactly this (tested awake:
  advertising enabled, BlueZ restored afterwards). Alternative: a small kernel patch (bluetooth module parameter
  to skip `hci_pause_advertising_sync`), not needed for now.
- **Controller power across suspend:** `bcm_suspend` only sets flow control and drops BT_DEV_WAKE (EE1) - the
  chip goes into its low-power mode and keeps running from its 32 kHz LPO (Palmas clk32kgaudio). It does not
  touch the shutdown GPIO (R1) or the rails (vbat = vdd_3v3_sys, vddio = vdd_1v8_vio); no NON_PERSISTENT_SETUP
  quirk. Host-wake U6 = LP0 wake7 (stock arms it); with only advertising the controller has nothing to report,
  so no wakes are expected. Open for LP0: whether clk32kgaudio and the R1 pad level survive LP0 (stock Android
  keeps Bluetooth on in LP0, so the hardware can).
- **Drain estimate:** the BCM4354 advertising every 2 s should add well under 1 mA (VERIFY by measurement). The
  floor is the SoC state: LP1 measured ~54 mA (about 5 days from a full 6700 mAh battery), stock LP0 ~5.7 mA
  (weeks). Standby wants LP0. A daily RTC wake can rotate the key and do a real power-off below ~5 %.

Test steps: `~/Projects/mipad-mocha/linux/notes/tonight-test.md`, section "Find My standby".

## 3. Lost mode (`milux-lostmode`)

- **Marking lost:** the owner runs `milux-antitheft-owner sign lost` on the laptop and publishes the line to the
  command channel. Lines are `base64url(json).base64url(ed25519 signature)`; the tablet checks the signature
  against the owner's public key, its device id and a sequence number higher than the last one (replays and
  forged messages are ignored, so an open relay topic is fine).
- **Channel** (pick one, the owner sets it up; nothing is registered by this package):
  - **ntfy** (recommended): `https://ntfy.sh` or a self-hosted ntfy server; two random topic names (commands,
    reports), generated by `milux-antitheft-owner init`. No account needed on ntfy.sh; anyone who guesses a
    topic sees only signed/encrypted blobs. The tablet polls (`/json?poll=1&since=`) - no open connection.
  - **URL:** any HTTPS URL serving the signed lines (own web space, a gist) + an endpoint that accepts POSTs.
  - **Matrix** (@psigod:tchncs.de) would need a bot account with an access token on the tablet and E2EE
    handling; not implemented. A Matrix-ntfy bridge can be added on the owner's side if wanted.
- **On "lost":** lock now (`milux-lockctl lock` in the seat0 user session), start the Find My beacon if keys
  exist, then every timer run (~5 min while lost) re-lock and send a report. "locate" sends one report; "found"
  ends lost mode (does not unlock).
- **Report:** time, Wi-Fi location from BeaconDB (only BSSIDs and signal levels are sent to beacondb.net;
  networks ending in `_nomap` are skipped), SSID, local IP, public IP (only if `ip_url` is set: an IP echo
  service of the owner's choice), battery, uptime. Sealed to the owner's X25519 key (ephemeral X25519 + HKDF-SHA256
  + ChaCha20-Poly1305); `milux-antitheft-owner decrypt` prints it with an OpenStreetMap link.
- **Idle cost:** one HTTPS poll per `poll_minutes` (default 15) while awake and online; nothing in suspend.
- Lost mode is its own opt-in (`/etc/milux/antitheft.conf`, `enabled=1`), separate from the location switch in
  Settings: the owner consents once at setup; location is only looked up while lost or on "locate".

Owner setup (for approval, nothing done yet):
1. Laptop: `milux-antitheft-owner init mocha-1` (keys in `~/.config/milux-antitheft-owner/`, back them up).
2. Tablet: put the printed config into `/etc/milux/antitheft.conf` (root 0600), `systemctl enable --now
   milux-lostmode.timer`.
3. Test: `milux-antitheft-owner sign locate | curl -d @- https://ntfy.sh/<command_topic>`, wait ≤ 15 min, then
   `curl -s "https://ntfy.sh/<report_topic>/json?poll=1&since=1h" | milux-antitheft-owner decrypt`.

### Remote wipe (plan only)

Not implemented. If ever wanted: a separate package/flag (`wipe_enabled=1` set locally on the tablet, never
remotely), a distinct command (`wipe`) that must carry a second signature from a separate offline key, arrive
twice at least 10 min apart and only act while the tablet has been in lost mode for 24 h. Action: with fscrypt
home encryption (milux-lock) it is enough to destroy the protector/key material and reboot (fast, no flash
writes beyond the key files), then `fstrim`. Never touch partitions or the bootloader.

### Sound alert (design only, not tested)

A `sound` command could play a loud tone for 30 s at a fixed volume, restoring volume/mute after. Not implemented
(the tablet is in a silent workspace); it would also need care with the BCM4354 FM path (never run `mocha-fm on`).
