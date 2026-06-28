# NTConnector Monitor (web app)

A small, dependency-free web dashboard that monitors your NinjaTrader position
**through NTBridge** over the local network and lets you **flatten** from any
browser/phone on the LAN. Live price + position chart, position size, realized
PnL, and bridge/NT health.

```
 Browser (LAN)  ──HTTP/SSE──▶  ntmonitor (Docker, Node)  ──TCP──▶  NTBridge  ──ATI──▶  NinjaTrader
   chart + Flatten                streams state, relays                (must allow
                                  Flatten/ClosePosition                LAN connections)
```

It connects to NTBridge as just another protocol client — it does **not** talk
to NinjaTrader's ATI directly (that needs the Windows-only managed DLL).

## 1) Let NTBridge accept LAN connections

NTBridge listens on loopback only by default. Start it bound to all interfaces
so the container (and other LAN devices) can reach it:

```bat
NTBridge.exe port=36999 bind=0.0.0.0 nthost=127.0.0.1 ntport=36973
```

⚠️ **Security:** `bind=0.0.0.0` lets anyone on your LAN send commands (including
FLATTEN) to NinjaTrader. Only do this on a trusted network and **firewall TCP
36999** to the machine(s) you trust. The bridge prints a warning when bound
non-loopback.

## 2) Run the web app

From this `webapp/` folder:

```bash
docker compose up -d --build
```

Then open **http://<the-machine's-ip>:8080** from any device on the LAN.

### Configure (docker-compose.yml `environment:`)
| Var | Default | Meaning |
|-----|---------|---------|
| `BRIDGE_HOST` | `host.docker.internal` | Where NTBridge runs. Same machine as Docker → leave as-is. Another LAN box → set its IP (e.g. `192.168.1.50`). |
| `BRIDGE_PORT` | `36999` | NTBridge port. |
| `NT_ACCOUNT` | `Sim101` | Account to monitor / flatten. **Must match** what the study/bridge trades. |
| `NT_SYMBOL` | `FGBL 09-26` | NT instrument to monitor. Must match. |
| `PORT` | `8080` | Web UI port. |

- **Bridge on the same Windows machine as Docker Desktop:** keep
  `BRIDGE_HOST=host.docker.internal` (the included `extra_hosts` makes this work
  on Linux Docker too).
- **Bridge on a different machine:** set `BRIDGE_HOST` to that machine's LAN IP
  and you can remove the `extra_hosts` line.

## Run from the published image (GHCR)

Pushing to GitHub builds and publishes this image via
`.github/workflows/docker-publish.yml` to
`ghcr.io/<owner>/<repo>:latest`. To run it without building locally:

```bash
docker run -d --name ntconnector-monitor -p 8080:8080 \
  -e BRIDGE_HOST=192.168.0.243 -e BRIDGE_PORT=36999 \
  -e NT_ACCOUNT=Playback101 -e "NT_SYMBOL=6E 09-26" \
  --add-host host.docker.internal:host-gateway \
  ghcr.io/<owner>/<repo>:latest
```

(Make the GHCR package public in your repo's *Packages* settings if you want to
pull it without authenticating.)

## What it shows / does
- **Position** (signed qty, LONG/SHORT/flat, colored).
- **Live chart**: streaming last price, background tinted by position, a
  position-history strip along the bottom. Self-contained canvas — no CDN, works
  offline.
- **Last / Bid / Ask**, **Realized PnL**, account, and **Bridge/NT health pills**.
- **FLATTEN THIS POSITION** → `CLOSEPOSITION` for the configured account+symbol.
- **FLATTEN EVERYTHING** → `FLATTENEVERYTHING` (all accounts/connections).
  Both require a confirm and are disabled unless bridge+NT are healthy.

## Notes / limits
- The monitor sees **position, market data, account, and connection state**.
  Individual SL/TP order rows are reported by the bridge only to the connection
  that placed them (the Sierra study), so they're not shown here — position is.
- Streaming is via SSE (`/events`); it auto-reconnects. The server auto-reconnects
  to NTBridge every 2 s if it drops, and the UI shows BRIDGE DOWN/STALLED.
- This is a LAN tool with no authentication. Don't expose it to the internet.
