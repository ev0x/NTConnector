# NTConnector — Sierra Chart ⇄ NinjaTrader 8 ATI bridge

Trade from **Sierra Chart** (the master) and have your orders mirrored into
**NinjaTrader 8** through NinjaTrader's Automated Trading Interface (ATI).
Limit entries with stop-loss / take-profit are sent to NT, dragging a stop or
target in Sierra moves it in NT, flattening in Sierra flattens in NT, and NT's
fills / positions / account / connection state are monitored and reported back
onto your Sierra chart.

---

## Why there are two pieces (read this first)

NinjaTrader's classic native ATI DLL, **`NtDirect.dll`, is 32-bit only and was
discontinued in April 2023.** Modern Sierra Chart is **64-bit**, and ACSIL
studies run *inside* the 64-bit Sierra Chart process. A 64-bit process cannot
load a 32-bit DLL in-process, so a Sierra study **cannot** call `NtDirect.dll`
directly. The surviving, supported ATI query API is the managed
**`NinjaTrader.Client.dll`** (.NET) — which a native C++ study also can't host
cleanly.

So NTConnector is split in two:

```
   ┌────────────────────────┐        localhost TCP        ┌─────────────────────┐        ATI         ┌──────────────┐
   │  Sierra Chart (64-bit)  │  line protocol, port 36999  │   NTBridge (C# .NET) │  NinjaTrader.Client │ NinjaTrader 8 │
   │  NTConnector.cpp study  │ ──────────────────────────▶ │   Program.cs         │ ──────────────────▶ │  (ATI server) │
   │  • reads SC orders/pos  │ ◀────────────────────────── │   • sends commands   │ ◀────────────────── │  port 36973   │
   │  • renders NT status    │   HB / status / fills       │   • polls NT status  │   fills, position   │              │
   └────────────────────────┘                             └─────────────────────┘                    └──────────────┘
```

- **`NTConnector.cpp`** — the Sierra Chart ACSIL study (64-bit DLL). The
  *master*. Watches your Sierra working orders and position and decides what NT
  should do. Renders NT/bridge status on the chart.
- **`bridge/`** — a small C# console app (`NTBridge`) that owns all NinjaTrader
  ATI interaction via `NinjaTrader.Client.dll`. It runs alongside Sierra Chart
  and NinjaTrader on the same Windows machine.

Both run on **Windows** (where Sierra Chart and NinjaTrader live).

---

## How it works

Sierra Chart is the source of truth. You place/modify/cancel orders using
Sierra's normal chart or DOM trading (recommended: **Trade Simulation mode** so
Sierra manages the order lifecycle locally). The study continuously:

1. Reads every **working** Sierra order for the configured symbol
   (`sc.GetOrderByIndex`) and your Sierra position (`sc.GetTradePosition`).
2. Maps each order to NT parameters:
   | Sierra order type        | NT order type | Prices sent                    |
   |--------------------------|---------------|--------------------------------|
   | Limit / MIT / Limit-chase| `LIMIT`       | limit = `Price1`               |
   | Stop / trailing stop     | `STOPLIMIT`*  | stop = `Price1`, limit = trigger ± offset (*`STOPMARKET` if "Send SL as Stop-Limit" = No) |
   | Stop-limit               | `STOPLIMIT`   | stop = `Price1`, limit=`Price2`|
   | Market                   | `MARKET`      | —                              |
   - Attached **stop + target that are OCO in Sierra** are sent to NT with a
     shared OCO id, so a fill on one cancels the other in NT too.
3. Diffs against what it has already sent to NT and emits only the deltas:
   - new working order → **PLACE**
   - price/qty changed (you dragged a stop/target) → **CHANGE**
   - order no longer working / cancelled in Sierra → **CANCEL**
4. When Sierra goes flat (no position, no working orders), it sends
   **CLOSEPOSITION** to NT (optional, on by default), and re-issues it if NT is
   still reporting a position (drift repair).

Each NT order id is derived deterministically from the Sierra order
(`SC<InternalOrderID>`) so the two sides stay correlated.

The bridge polls NT every ~250 ms for order status, fills, average fill price,
market position, realized PnL, market data, and NT connection state, and pushes
changes back. The study shows all of it and **alerts if the bridge goes
down/stalls** (heartbeat older than the configured timeout) so you always know
whether your orders are actually reaching NT.

---

## What is monitored / reported back

- **Bridge link**: `UP` / `STALLED` (heartbeat too old) / `DISCONNECTED`, with a
  Message Log alert on any transition while sending is enabled.
- **NT ATI connection**: connected / not connected (`Connected()`).
- **NT market position**: signed quantity for the instrument+account.
- **Per-order status**: NT `OrderStatus`, filled quantity, average fill price —
  logged to the Sierra Message Log on every change (so you see fills/cancels/rejects).
- **Account**: realized PnL.
- **Market data**: NT last / bid / ask for the instrument.

---

## Prerequisites

- Windows, with **Sierra Chart (64-bit)** and **NinjaTrader 8** installed.
- A **.NET SDK** (or Visual Studio / MSBuild) to build the C# bridge once.
  `NinjaTrader.Client.dll` is .NET Framework, so the bridge targets **.NET
  Framework 4.8** — make sure the .NET Framework 4.8 targeting pack is
  available (Visual Studio "Desktop development" workload, or the standalone
  developer pack).
- `NinjaTrader.Client.dll`, normally at
  `C:\Program Files (x86)\NinjaTrader 8\bin64\NinjaTrader.Client.dll` (64-bit).

---

## 1) Enable the NinjaTrader ATI

In NinjaTrader 8: **Tools → Options → Automated trading interface → General**

- Enable **"AT Interface"**.
- Note/leave the **ATI server port** at the default **36973** (the bridge uses
  this; override with `ntport=` if you change it).
- Make sure the account you'll trade (e.g. `Sim101`) exists and is connected.

---

## 2) Build & run the C# bridge

From the `bridge/` folder:

```bat
dotnet build -c Release
```

If NinjaTrader is installed somewhere non-standard, point the build at the DLL:

```bat
dotnet build -c Release /p:NtClientDll="D:\NinjaTrader 8\bin64\NinjaTrader.Client.dll"
```

Run it (defaults shown):

```bat
bin\Release\net48\NTBridge.exe port=36999 nthost=localhost ntport=36973 poll=250
```

You should see `NinjaTrader.Client SetUp rc=0` and
`listening for Sierra Chart study connections...`. Leave it running whenever you
trade. (You can also add it to NinjaTrader/Windows startup.)

> The bridge **must match the bitness of the `NinjaTrader.Client.dll` it
> references.** The csproj builds **x64** and references `bin64`. If you must use
> the 32-bit client (`bin\NinjaTrader.Client.dll`), set `<PlatformTarget>x86`.

---

## 3) Build & add the Sierra Chart study

1. Copy `NTConnector.cpp` into Sierra Chart's data folder (the folder that holds
   the ACSIL headers — same place as `sierrachart.h`; typically
   `C:\SierraChart\ACS_Source\`).
2. In Sierra Chart: **Analysis → Build Custom Studies DLL → "Build" (Remote
   Build / Build)**. This compiles a **64-bit** DLL. Confirm the build log
   reports success. *(No extra linker libraries or build flags are required —
   the study loads `ws2_32.dll` at runtime, so it builds cleanly under Sierra's
   MinGW remote build. If you ever see `undefined reference to __imp_WSAStartup`,
   you have an older copy of `NTConnector.cpp` that linked Winsock statically.)*
3. On a chart of the instrument you want to trade:
   **Studies → Add Custom Study → "NTConnector - NinjaTrader ATI Bridge"**.

---

## 4) Configure the study (Inputs)

| Input | Default | Notes |
|-------|---------|-------|
| **Enabled (send to NinjaTrader)** | **No** | OFF by default for safety. Turn on when ready. |
| **Sierra Symbol** | *(blank)* | Blank = this chart's symbol. Set explicitly if mirroring a different symbol. |
| **NinjaTrader Symbol** | `ES 09-26` | NT's instrument string. **Per-end symbol mapping** — see below. |
| **NinjaTrader Account** | `Sim101` | The NT account to trade. |
| **Bridge Host** | `127.0.0.1` | Where the bridge runs. Must be a numeric **IPv4 address** (hostnames are not resolved; the bridge is local). |
| **Bridge TCP Port** | `36999` | Must match the bridge's `port=`. |
| **Mirror only Simulated Sierra orders** | **Yes** | Only mirrors Sierra *sim* orders. Keep ON while testing. |
| **Close NT position when Sierra goes flat** | Yes | Sends CLOSEPOSITION on flatten + drift repair. |
| **Bridge heartbeat timeout (seconds)** | `5` | Older than this with no heartbeat → "STALLED" + alert. |
| **Show status text on chart** | Yes | On-chart status readout (green/amber/red). |
| **Send Stop-Loss as Stop-Limit** | Yes | Plain Sierra stops are sent to NT as `STOPLIMIT` (caps slippage on deep-liquidity instruments like FGBL). Off = `STOPMARKET`. A Sierra stop-limit is always sent as `STOPLIMIT`. |
| **Stop-Limit offset (ticks past trigger)** | `2` | Limit is placed this many ticks on the *fill side* of the stop trigger (SELL stop: below; BUY stop: above) so a triggered protective stop still executes. `0` = limit at the trigger. |
| **Send SL/TP only after NT entry fills** | Yes | Attached exit orders (SL/TP) are placed in NT only once NT actually holds a **position** (entry filled — whether via a mirrored resting order or a position-sync market order). Prevents a resting stop/limit from opening an unintended position when fills aren't aligned. |
| **Mirror market/position entries to NT** | Yes | Supports **market entries**: a market order fills instantly in Sierra and never becomes a working order, so it can't be mirrored as a resting order. When this is on, the study detects the resulting Sierra position and sends NT a matching **MARKET** order. Suppressed whenever a resting entry order exists (in Sierra or still working in NT) so it never doubles up with order-mirroring. Only *adds* toward the position (entries/scale-ins); exits and flatten use the OCO/CLOSE paths. |

### Symbol mapping (each end)

The two platforms name instruments differently. Set the **Sierra Symbol** (left
end) and the **NinjaTrader Symbol** (right end) independently, e.g.:

| Sierra Symbol | NinjaTrader Symbol |
|---------------|--------------------|
| `ESU26-CME` / chart symbol | `ES 09-26` |
| `NQU26-CME` | `NQ 09-26` |
| `MESU26` | `MES 09-26` |

Run one study instance per chart/instrument; each can map a different pair.

---

## Typical workflow

1. Start NinjaTrader (ATI enabled), connect your data/account.
2. Start `NTBridge.exe`.
3. Open the Sierra chart with the NTConnector study; verify the on-chart status
   shows **Bridge: UP** and **NT: CONNECTED** (green).
4. Set the correct NT symbol/account, then flip **Enabled = Yes**.
5. Place a limit entry with attached stop/target in Sierra (Trade Sim). Watch:
   - NT receives the entry; on fill the OCO stop+target are working in NT.
   - Drag the stop or target in Sierra → it moves in NT.
   - Flatten in Sierra → NT position closes and working orders cancel.
   - Fills/cancels/rejects appear in Sierra's **Message Log**.

---

## Wire protocol (reference)

Newline-terminated lines, fields separated by `|`, payload as `key=value`.

**Study → Bridge**
```
HELLO|account=Sim101|ntsym=ES 09-26|proto=1
PLACE|id=SC12|action=BUY|qty=2|type=LIMIT|limit=5000.25|stop=0|tif=GTC|oco=OCO12
CHANGE|id=SC12|qty=2|limit=5000.50|stop=0
CANCEL|id=SC12
CLOSE
FLATTEN
PING
```
**Bridge → Study**
```
HB|t=<ms>|ntup=1
NTCONN|connected=1
POS|qty=2|avg=0
ACCT|rpnl=123.50
MKT|last=5001.00|bid=5000.75|ask=5001.00
ORD|id=SC12|status=Filled|filled=2|avg=5000.25
ACK|id=SC12|rc=0          (rc=0 success, rc=-1 NT command error)
ERR|msg=...
```

---

## Failure modes & behaviour

- **Bridge not running / crashes** → study shows **Bridge: DISCONNECTED** (red)
  and logs "BRIDGE DOWN/STALLED — orders are NOT reaching NinjaTrader!". The
  worker thread auto-reconnects once per second; recovery is logged.
- **Bridge alive but NT not connected** → **NT: NOT CONNECTED** (amber). Commands
  return `rc=-1`; nothing is sent to a broker.
- **Study disabled** → reads/monitors but sends nothing (status shows DISABLED).
- **Config changed** (host/port/account/NT symbol) → the study tears down and
  re-establishes the bridge connection and clears its sent-order memory.

---

## Limitations / notes

- **Resting orders are mirrored as orders; market entries are mirrored as
  position.** Resting limit/stop orders are sent to NT as real resting orders.
  A *market* entry fills instantly in Sierra and never becomes a working order,
  so (with "Mirror market/position entries to NT" on) it is matched by sending
  NT a MARKET order sized to the Sierra position. Scale-outs/partial exits and
  reversals via market are **not** fully reconciled — only entries/scale-ins are
  added, and exits/flatten go through the OCO/CLOSE paths.
- **Sierra is the master.** This is a one-way mirror Sierra→NT plus
  status-back. It does not import NT-originated orders into Sierra.
- **OCO/bracket activation** follows Sierra's lifecycle: the stop/target are
  placed in NT once they become working in Sierra (i.e. after the entry fills).
- **Price field mapping** assumes Sierra's convention (`Price1`=primary,
  `Price2`=secondary). Verify with your order types in sim before going live.
- `qty` is sent as an integer (futures contracts). Fractional sizes aren't used.

---

## ⚠️ Risk warning

This software routes trading commands to NinjaTrader and can place, modify, and
cancel **real orders**. It is provided as-is, with no warranty. **Test
exhaustively** with NinjaTrader **Sim101** and Sierra Chart **Trade Simulation**
before considering any live account. You are solely responsible for all orders
and resulting positions. Always keep a manual kill-switch (NinjaTrader's own
Flatten Everything / disconnect) available.

---

## Files

| File | Purpose |
|------|---------|
| `NTConnector.cpp` | Sierra Chart ACSIL study (64-bit). The master / monitor. |
| `bridge/Program.cs` | C# bridge: TCP server ⇄ NinjaTrader.Client.dll. |
| `bridge/NTBridge.csproj` | Build file (net48, x64, references NinjaTrader.Client.dll). |
| `webapp/` | Dockerized LAN monitor + flatten dashboard (connects to the bridge). See `webapp/README.md`. |
| `*.h` | Sierra Chart ACSIL headers (provided by Sierra Chart). |

## Optional: LAN monitor web app

`webapp/` is a small dockerized dashboard that connects to NTBridge over the
network and shows your live position on a streaming chart, with **Flatten**
buttons usable from any phone/PC on the LAN. To use it, start the bridge bound to
the network and bring up the container:

```bat
NTBridge.exe port=36999 bind=0.0.0.0 nthost=127.0.0.1 ntport=36973
```
```bash
cd webapp && docker compose up -d --build   # then open http://<host-ip>:8080
```

⚠️ `bind=0.0.0.0` exposes command access (incl. FLATTEN) to the whole LAN —
firewall TCP 36999 and only use it on a trusted network. Full details in
`webapp/README.md`.
