### Tip up front:  
If you want to download this product already packaged, look under 'Releases' for the latest version. Download it, unblock it if necessary (Right Click Properties, Unblock), upload it to your device, and start it.

# Port Testing

**The fun way to test ports, check latency and look for packet loss.** Your cameras play Pong and Battleship against each other, and every bounce and every shot tells you how the network between them is doing.

![Two cameras playing Pong over UDP, with round trip and loss beside the court](docs/images/play-pong.png)

Port Testing is an app for Axis cameras that shows, live, whether two devices can reach each other and how well: the cameras play games against each other over the network, and an instant port check answers "does this address answer on this port?".

- **Pong over UDP:** 30 small updates a second each way. A lost update shows as the ball skipping. Shows round trip, loss and bytes a second.
- **Battleship over TCP:** one short text line per shot (`SHOT C5`, `C5 HIT`). Shows that a TCP port opens and carries traffic, at a speed you pick.
- **Port check:** type an address and a port, pick TCP or UDP, press Check. The answer comes in about a second: Open, Refused, or No answer. UDP checks against another device running Port Testing are echoed back and timed.

![Battleship over TCP: both fleets, and every shot as it went over the wire](docs/images/play-battleship.png)

![Instant port checks: open, refused, no answer, and a UDP echo](docs/images/port-check.png)

You start a match and watch; the cameras play by themselves. A match ends when it is won, when the time is up (5 minutes by default, 15 at most), or when someone presses Stop.

## Pages

| Tab | What it does |
|---|---|
| Port check | The instant check, with the last 20 answers |
| Play | Pick a device, a game, a length; watch the court or the two boards, the port it is played on, and the live figures |
| Devices | The other devices this camera may play against: name, address, pair code, live status and round trip, Test |
| Results | The last 50 matches and repeated checks (30 days), with IP, protocol and port. Export as CSV |
| Settings | Allowed networks, ports, match lengths, Link trouble limits, and copy settings to other cameras |

![Devices: who answers, how fast, and whose clock is off](docs/images/devices.png)

![Results: every match and repeated check, with IP, protocol and port](docs/images/results.png)

## How two devices trust each other

Type the same **pair code** on both devices (the Generate button makes one). Every invite between them is signed with it, so only a device with the same code can start a match. A match's own game port opens only for that match and only for the other device's address. With **Encrypt** on, every update and shot is sealed with AES-256-GCM under a key made for that match; with it off, every move is readable in a packet capture, which is the point when you want to watch the traffic.

Default ports: invites TCP 5300 (open while the app runs), Battleship TCP 5301 and Pong UDP 5302 (open only during a match). Nothing is sent to or answered from addresses outside the allowed networks.

**Keep the clocks together.** A signed invite more than 2 minutes off the receiving device's clock is refused, so a recorded message can't be played again later. Set both devices to the same NTP server. The Devices tab warns from 1 minute apart and shows **Clocks 4 min 34 s apart** (for example) when they are past the limit.

## Works with [Data Bender](https://github.com/Isaac87792/Axis-ACAP-DataBender) and [Resource Monitor](https://github.com/Isaac87792/Axis-ACAP-ResourceMonitor)

- **Camera events:** `Match playing`, `Link trouble` (round trip or loss over your limits for 10 s, or a device that stops answering) and `Match won`, with the fields `camera`, `game`, `rtt_ms`, `lost` and `score`. Use them in camera rules, or rename them with [Data Bender](https://github.com/Isaac87792/Axis-ACAP-DataBender) for your video management system... although I'm not sure why you would need to do this, but you can!
- **Metrics:** the `metrics` endpoint gives round trip, loss and refusals per device, and the matches of the last 24 hours, as JSON or as Prometheus text (`metrics?format=prom`).
- **Start from another app:** `start` (POST, JSON) starts a match or a port check.

## Built to be a good guest on the camera

Runs at a lower priority than the camera's own work, keeps every list bounded, watches its own memory and restarts itself cleanly if it ever passes its limit, and shows its own CPU and memory use in the resource bar.

## Requirements

- An Axis camera with an **ARTPEC-8 or newer** chip (aarch64), AXIS OS 12.8 up to AXIS OS 13.
- Releases are signed, so they install on AXIS OS 13, which accepts signed apps only.
- **On AXIS OS 12 older than 12.8?** Upgrade to 12.8 or later before you move to AXIS OS 13, then reinstall this app. Older 12.x firmware doesn't keep the app's signature, so after the move to AXIS OS 13 the app shows as unsigned and may not run.
- Two devices running Port Testing for matches and UDP echo checks; TCP checks work against any device.
- Both devices' clocks within 2 minutes of each other (the same NTP server on both).

## Install

1. Download the `.eap` file from Releases.
2. In the camera's web page, open **Apps**, choose **Add app** and select the file.
3. Start **Port Testing** and open it. Add the other device on the Devices tab, with the same pair code on both.

## License

See [LICENSE](LICENSE). `app/ACAP.c`, `app/ACAP.h` and `app/cJSON.*` keep their own licenses (`app/LICENSE`).
