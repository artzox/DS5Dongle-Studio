# Starting a powered-off PC with the controller

USB remote wakeup can only wake a PC that sleeps (S3). With `ENABLE_WOL` the dongle
can also start a PC that is fully off (S5): when a controller connects and the USB
host does not answer, it joins the home Wi-Fi and broadcasts a Wake-on-LAN packet.

The option is off by default. Without it none of this code is built.

    cmake .. -DENABLE_WOL=ON [-DWOL_WIFI_COUNTRY=CYW43_COUNTRY_...]

## Requirements

- The USB port keeps its power when the PC is off.
- The PC is wired to the same network as the 2.4 GHz Wi-Fi, and Wake-on-LAN is
  enabled in the BIOS. On Windows, fast startup may have to be turned off.
- For waking from sleep, also enable *Wake* in the config portal, as before.

## How it works

1. A controller connects. If USB frames arrive from the host, nothing happens.
2. If the host stays silent for 3 s, the dongle joins Wi-Fi (up to 6 attempts) and
   sends a short burst of magic packets for one or two MAC addresses.
3. Wi-Fi is switched off again. One more burst follows after 45 s if the PC is still
   silent. The controller is kept connected for up to 150 s meanwhile.

Wi-Fi is off whenever the PC runs, except during a test or setup. While it is on,
the fast page scan and the pairing inquiry are relaxed or paused, because they
otherwise use all of the shared radio's air time.

## Setup

The dongle opens the network `DS5-Setup` (password `ds5dongle`) when nothing is
configured, or after four BOOTSEL clicks. The page at http://192.168.4.1 asks for the
Wi-Fi name and password and the MAC address of the PC. It closes after a successful
save or after 10 minutes. The Wi-Fi password is stored unencrypted in flash and is
never reported back over USB.

LED: slow blink = setup network, very fast = joining Wi-Fi, double flash = sending,
triple flash = Wi-Fi error, short blip every 3 s = powered without a controller.

## USB commands

`SET 0x80: 66 70 <sub> ...`

| sub | meaning |
|---|---|
| `10 off len data` | fill the staged settings (`WolConfig` in `src/wol.cpp`) |
| `11` | validate and store them |
| `12` | send a test packet now |
| `13` | clear the "started by the controller" flag |
| `14` | erase the settings |

`SET 0x80: 66 71`, then `GET 0x84` returns `66 71` and the status bytes written by
`wol_status()`. Bit 2 of the second status byte says that a controller connected
while the PC was asleep or off, so a logon script can open Big Picture only then.
The status also counts restarts and stores where the last crash happened.

## SDK patch

`patches/pico-sdk-2.2.0-cybt-reread.patch` makes the SDK's shared Bluetooth/Wi-Fi bus
driver re-read implausible ring indices instead of failing at once. All hardware
tests used it. Whether it is strictly necessary has not been established.
