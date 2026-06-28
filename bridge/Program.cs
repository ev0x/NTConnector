// ============================================================================
//  NTBridge - Program.cs
//
//  Companion bridge process for the NTConnector Sierra Chart study.
//
//  It listens on a localhost TCP port for the Sierra Chart study, translates
//  the study's line-protocol commands into NinjaTrader ATI calls via the
//  managed NinjaTrader.Client.dll, and continuously polls NinjaTrader for
//  order / position / account / market-data / connection status which it pushes
//  back to the study.
//
//  This exists because NinjaTrader's native 32-bit NtDirect.dll cannot be
//  loaded by 64-bit Sierra Chart. The managed NinjaTrader.Client.dll exposes
//  the same ATI functions and is referenced by this small .NET program instead.
//
//  Build: see bridge/NTBridge.csproj and the README. Reference the
//  NinjaTrader.Client.dll that matches this program's bitness (bin64 for x64).
//
//  Protocol (newline-terminated, fields separated by '|', payload key=value):
//    Study -> Bridge:
//      HELLO|account=Sim101|ntsym=ES 09-26|proto=1
//      PLACE|id=SC12|action=BUY|qty=2|type=LIMIT|limit=5000.25|stop=0|tif=GTC|oco=OCO12
//      CHANGE|id=SC12|qty=2|limit=5000.50|stop=0
//      CANCEL|id=SC12
//      CLOSE                         (CLOSEPOSITION for this account+instrument)
//      FLATTEN                       (FLATTENEVERYTHING)
//      PING
//    Bridge -> Study:
//      HB|t=<ms>|ntup=1
//      NTCONN|connected=1
//      POS|qty=2|avg=5000.25
//      ACCT|rpnl=123.50
//      MKT|last=5001.00|bid=5000.75|ask=5001.00
//      ORD|id=SC12|status=Filled|filled=2|avg=5000.25
//      ACK|id=SC12|rc=0
//      ERR|msg=...
// ============================================================================

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;

namespace NTBridge
{
    internal static class Program
    {
        private static int _port = 36999;
        private static string _bind = "127.0.0.1"; // listen address; use 0.0.0.0 to allow LAN/Docker
        private static string _ntHost = "localhost";
        private static int _ntPort = 36973;      // NinjaTrader ATI server default port
        private static int _pollMs = 250;

        // The NinjaTrader managed client (NinjaTrader.Client.Client). All calls
        // to it are serialized through _ntLock because it is not thread-safe.
        private static readonly object _ntLock = new object();
        private static NinjaTrader.Client.Client _nt;

        private static readonly object _clientsLock = new object();
        private static readonly List<StudyConn> _clients = new List<StudyConn>();

        // Latest position "levels" (entry/PnL/SL/TP/precision) reported by a study,
        // keyed by NT instrument, relayed to monitor clients. Guarded by itself.
        private static readonly Dictionary<string, string> _levels = new Dictionary<string, string>();

        private static volatile bool _running = true;

        private static void Main(string[] args)
        {
            ParseArgs(args);

            Console.WriteLine($"[NTBridge] starting. Listen port={_port}  NT ATI={_ntHost}:{_ntPort}  poll={_pollMs}ms");

            // Initialise the NinjaTrader client. Failure here is non-fatal: the
            // bridge still runs and reports NT as not-connected so the study can
            // show the problem.
            try
            {
                _nt = new NinjaTrader.Client.Client();
                lock (_ntLock)
                {
                    int rc = _nt.SetUp(_ntHost, _ntPort);
                    _nt.ConfirmOrders(0); // suppress NinjaTrader order confirmation dialogs
                    Console.WriteLine($"[NTBridge] NinjaTrader.Client SetUp rc={rc}");
                }
            }
            catch (Exception ex)
            {
                _nt = null;
                Console.WriteLine("[NTBridge] WARNING: could not initialise NinjaTrader.Client: " + ex.Message);
                Console.WriteLine("[NTBridge] Check NinjaTrader.Client.dll is present and bitness matches this build.");
            }

            var pollThread = new Thread(PollLoop) { IsBackground = true, Name = "poll" };
            pollThread.Start();

            Console.CancelKeyPress += (s, e) => { _running = false; };

            // Accept loop (runs on main thread).
            TcpListener listener = null;
            try
            {
                IPAddress bindAddr = (_bind == "0.0.0.0" || _bind == "*")
                    ? IPAddress.Any : IPAddress.Parse(_bind);
                listener = new TcpListener(bindAddr, _port);
                listener.Start();
                Console.WriteLine($"[NTBridge] listening on {bindAddr}:{_port} for study/monitor connections...");
                if (!IPAddress.IsLoopback(bindAddr))
                    Console.WriteLine("[NTBridge] WARNING: bound to a non-loopback address - anyone on the LAN can send commands (incl. FLATTEN). Firewall this port.");
                while (_running)
                {
                    if (!listener.Pending())
                    {
                        Thread.Sleep(50);
                        continue;
                    }
                    TcpClient tcp = listener.AcceptTcpClient();
                    var conn = new StudyConn(tcp);
                    lock (_clientsLock) { _clients.Add(conn); }
                    var t = new Thread(() => ClientLoop(conn)) { IsBackground = true, Name = "client" };
                    t.Start();
                    Console.WriteLine("[NTBridge] study connected from " + conn.RemoteEndpoint);
                }
            }
            catch (Exception ex)
            {
                Console.WriteLine("[NTBridge] listener error: " + ex.Message);
            }
            finally
            {
                try { listener?.Stop(); } catch { }
                try { lock (_ntLock) { _nt?.TearDown(); } } catch { }
            }
        }

        private static void ParseArgs(string[] args)
        {
            foreach (var a in args)
            {
                var kv = a.TrimStart('-', '/').Split('=');
                if (kv.Length != 2) continue;
                switch (kv[0].ToLowerInvariant())
                {
                    case "port": int.TryParse(kv[1], out _port); break;
                    case "bind": _bind = kv[1]; break;
                    case "nthost": _ntHost = kv[1]; break;
                    case "ntport": int.TryParse(kv[1], out _ntPort); break;
                    case "poll": int.TryParse(kv[1], out _pollMs); break;
                }
            }
        }

        // --------------------------------------------------------------------
        //  Per-study connection
        // --------------------------------------------------------------------
        private sealed class StudyConn
        {
            public readonly TcpClient Tcp;
            public readonly NetworkStream Stream;
            public readonly StreamReader Reader;
            public readonly object WriteLock = new object();
            public string RemoteEndpoint;

            public volatile bool Alive = true;
            public string Account = "Sim101";
            public string Instrument = "";

            // Order ids we have placed for this study, with last reported status,
            // so we only emit ORD updates on change.
            public readonly Dictionary<string, string> OrderSig = new Dictionary<string, string>();
            // Last sent position/account/market signatures to suppress duplicates.
            public string PosSig = "";
            public string AcctSig = "";
            public string MktSig = "";
            public string LvlSig = "";

            public StudyConn(TcpClient tcp)
            {
                Tcp = tcp;
                Tcp.NoDelay = true;
                Stream = tcp.GetStream();
                Reader = new StreamReader(Stream, Encoding.ASCII);
                RemoteEndpoint = tcp.Client.RemoteEndPoint?.ToString() ?? "?";
            }

            public void Send(string line)
            {
                try
                {
                    byte[] buf = Encoding.ASCII.GetBytes(line + "\n");
                    lock (WriteLock) { Stream.Write(buf, 0, buf.Length); }
                }
                catch { Alive = false; }
            }
        }

        private static void ClientLoop(StudyConn conn)
        {
            try
            {
                string line;
                while (_running && conn.Alive && (line = conn.Reader.ReadLine()) != null)
                {
                    line = line.Trim();
                    if (line.Length == 0) continue;
                    HandleCommand(conn, line);
                }
            }
            catch (Exception ex)
            {
                Console.WriteLine("[NTBridge] client read error: " + ex.Message);
            }
            finally
            {
                conn.Alive = false;
                try { conn.Tcp.Close(); } catch { }
                lock (_clientsLock) { _clients.Remove(conn); }
                Console.WriteLine("[NTBridge] study disconnected " + conn.RemoteEndpoint);
            }
        }

        private static Dictionary<string, string> Parse(string line, out string type)
        {
            var parts = line.Split('|');
            type = parts[0];
            var d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            for (int i = 1; i < parts.Length; i++)
            {
                int eq = parts[i].IndexOf('=');
                if (eq >= 0) d[parts[i].Substring(0, eq)] = parts[i].Substring(eq + 1);
            }
            return d;
        }

        private static double D(Dictionary<string, string> f, string k, double def = 0)
        {
            return f.TryGetValue(k, out var v) &&
                   double.TryParse(v, NumberStyles.Any, CultureInfo.InvariantCulture, out var d) ? d : def;
        }

        private static int I(Dictionary<string, string> f, string k, int def = 0)
        {
            return f.TryGetValue(k, out var v) && int.TryParse(v, out var i) ? i : def;
        }

        private static string S(Dictionary<string, string> f, string k, string def = "")
        {
            return f.TryGetValue(k, out var v) ? v : def;
        }

        private static void HandleCommand(StudyConn conn, string line)
        {
            var f = Parse(line, out string type);
            type = type.ToUpperInvariant();

            switch (type)
            {
                case "HELLO":
                    conn.Account = S(f, "account", conn.Account);
                    conn.Instrument = S(f, "ntsym", conn.Instrument);
                    Console.WriteLine($"[NTBridge] HELLO account={conn.Account} instrument='{conn.Instrument}'");
                    SafeNt(() => _nt?.SubscribeMarketData(conn.Instrument));
                    conn.Send($"ACK|id=HELLO|rc=0");
                    break;

                case "PING":
                    conn.Send($"HB|t={NowMs()}|ntup={(NtConnected() ? 1 : 0)}");
                    break;

                case "SCPOS":
                {
                    // Study reporting position levels; store and relay to monitors.
                    int bar = line.IndexOf('|');
                    string payload = bar >= 0 ? line.Substring(bar + 1) : "";
                    if (!string.IsNullOrEmpty(conn.Instrument))
                        lock (_levels) { _levels[conn.Instrument] = payload; }
                    break;
                }

                case "PLACE":
                {
                    string id = S(f, "id");
                    if (I(f, "qty") <= 0)
                    {
                        conn.Send($"ERR|msg=PLACE {id} rejected: qty<=0");
                        Console.WriteLine($"[NTBridge] PLACE {id} REJECTED qty<=0");
                        break;
                    }
                    int rc = NtCommand("PLACE", conn.Account, conn.Instrument,
                        S(f, "action"), I(f, "qty"), S(f, "type"),
                        D(f, "limit"), D(f, "stop"), S(f, "tif", "GTC"),
                        S(f, "oco"), id);
                    lock (conn.OrderSig) { conn.OrderSig[id] = ""; }
                    conn.Send($"ACK|id={id}|rc={rc}");
                    Console.WriteLine($"[NTBridge] PLACE {id} {S(f,"action")} {I(f,"qty")} {S(f,"type")} L={D(f,"limit")} S={D(f,"stop")} oco={S(f,"oco")} rc={rc}");
                    break;
                }

                case "CHANGE":
                {
                    string id = S(f, "id");
                    if (I(f, "qty") <= 0)
                    {
                        conn.Send($"ERR|msg=CHANGE {id} rejected: qty<=0");
                        Console.WriteLine($"[NTBridge] CHANGE {id} REJECTED qty<=0");
                        break;
                    }
                    // For CHANGE, NT identifies the order by id; quantity must be > 0.
                    int rc = NtCommand("CHANGE", conn.Account, conn.Instrument,
                        "", I(f, "qty"), "", D(f, "limit"), D(f, "stop"),
                        "", "", id);
                    conn.Send($"ACK|id={id}|rc={rc}");
                    Console.WriteLine($"[NTBridge] CHANGE {id} L={D(f,"limit")} S={D(f,"stop")} rc={rc}");
                    break;
                }

                case "CANCEL":
                {
                    string id = S(f, "id");
                    int rc = NtCommand("CANCEL", conn.Account, conn.Instrument,
                        "", 0, "", 0, 0, "", "", id);
                    conn.Send($"ACK|id={id}|rc={rc}");
                    Console.WriteLine($"[NTBridge] CANCEL {id} rc={rc}");
                    break;
                }

                case "CLOSE":
                {
                    int rc = NtCommand("CLOSEPOSITION", conn.Account, conn.Instrument,
                        "", 0, "", 0, 0, "", "", "");
                    conn.Send($"ACK|id=CLOSE|rc={rc}");
                    Console.WriteLine($"[NTBridge] CLOSEPOSITION {conn.Instrument} rc={rc}");
                    break;
                }

                case "FLATTEN":
                {
                    int rc = NtCommand("FLATTENEVERYTHING", "", "", "", 0, "", 0, 0, "", "", "");
                    conn.Send($"ACK|id=FLATTEN|rc={rc}");
                    Console.WriteLine($"[NTBridge] FLATTENEVERYTHING rc={rc}");
                    break;
                }

                default:
                    conn.Send($"ERR|msg=unknown command {type}");
                    break;
            }
        }

        // --------------------------------------------------------------------
        //  NinjaTrader client wrappers (all serialized through _ntLock)
        // --------------------------------------------------------------------
        private static int NtCommand(string command, string account, string instrument,
            string action, int qty, string orderType, double limit, double stop,
            string tif, string oco, string orderId)
        {
            // NinjaTrader validates quantity > 0 for every command, even those
            // where quantity is irrelevant (CANCEL/CLOSEPOSITION/FLATTEN/etc).
            // Pass 1 for those; NT ignores the value but the validation passes.
            if (qty <= 0 &&
                (command == "CANCEL" || command == "CANCELALLORDERS" ||
                 command == "CLOSEPOSITION" || command == "CLOSESTRATEGY" ||
                 command == "FLATTENEVERYTHING" || command == "REVERSEPOSITION"))
            {
                qty = 1;
            }

            try
            {
                lock (_ntLock)
                {
                    if (_nt == null) return -1;
                    return _nt.Command(command, account, instrument, action, qty,
                        orderType, limit, stop, tif, oco, orderId, "", "");
                }
            }
            catch (Exception ex)
            {
                Console.WriteLine("[NTBridge] Command error: " + ex.Message);
                return -1;
            }
        }

        private static void SafeNt(Action a)
        {
            try { lock (_ntLock) { if (_nt != null) a(); } }
            catch (Exception ex) { Console.WriteLine("[NTBridge] NT call error: " + ex.Message); }
        }

        private static bool NtConnected()
        {
            try
            {
                lock (_ntLock)
                {
                    if (_nt == null) return false;
                    // Connected() returns 0 when connected to NinjaTrader.
                    return _nt.Connected(0) == 0;
                }
            }
            catch { return false; }
        }

        // --------------------------------------------------------------------
        //  Polling loop: query NT and push status to every connected study.
        // --------------------------------------------------------------------
        private static void PollLoop()
        {
            while (_running)
            {
                bool ntUp = NtConnected();
                long now = NowMs();

                List<StudyConn> snapshot;
                lock (_clientsLock) { snapshot = _clients.ToList(); }

                foreach (var conn in snapshot)
                {
                    if (!conn.Alive) continue;

                    // Heartbeat + NT connection state (always sent so the study
                    // can detect a stalled/dead bridge by heartbeat age).
                    conn.Send($"HB|t={now}|ntup={(ntUp ? 1 : 0)}");

                    // Relay study-reported position levels (entry/PnL/SL/TP) to
                    // this client for its instrument (study-sourced, not NT).
                    if (!string.IsNullOrEmpty(conn.Instrument))
                    {
                        string lvl = null;
                        lock (_levels) { _levels.TryGetValue(conn.Instrument, out lvl); }
                        if (!string.IsNullOrEmpty(lvl) && lvl != conn.LvlSig)
                        {
                            conn.LvlSig = lvl;
                            conn.Send("LVL|" + lvl);
                        }
                    }

                    if (!ntUp || string.IsNullOrEmpty(conn.Instrument))
                        continue;

                    try
                    {
                        // Position
                        int pos = 0;
                        lock (_ntLock) { if (_nt != null) pos = _nt.MarketPosition(conn.Instrument, conn.Account); }
                        string posSig = pos.ToString();
                        if (posSig != conn.PosSig)
                        {
                            conn.PosSig = posSig;
                            conn.Send($"POS|qty={pos}|avg=0");
                        }

                        // Account realized PnL
                        double rpnl = 0;
                        lock (_ntLock) { if (_nt != null) rpnl = _nt.RealizedPnL(conn.Account); }
                        string acctSig = rpnl.ToString("F2", CultureInfo.InvariantCulture);
                        if (acctSig != conn.AcctSig)
                        {
                            conn.AcctSig = acctSig;
                            conn.Send($"ACCT|rpnl={acctSig}");
                        }

                        // Market data
                        double last = 0, bid = 0, ask = 0;
                        lock (_ntLock)
                        {
                            if (_nt != null)
                            {
                                last = _nt.MarketData(conn.Instrument, 0);
                                bid = _nt.MarketData(conn.Instrument, 1);
                                ask = _nt.MarketData(conn.Instrument, 2);
                            }
                        }
                        string mktSig = $"{last}/{bid}/{ask}";
                        if (mktSig != conn.MktSig)
                        {
                            conn.MktSig = mktSig;
                            conn.Send(string.Format(CultureInfo.InvariantCulture,
                                "MKT|last={0}|bid={1}|ask={2}", last, bid, ask));
                        }

                        // Per-order status
                        List<string> ids;
                        lock (conn.OrderSig) { ids = conn.OrderSig.Keys.ToList(); }
                        foreach (var id in ids)
                        {
                            string status; int filled; double avg;
                            lock (_ntLock)
                            {
                                status = _nt?.OrderStatus(id) ?? "";
                                filled = _nt?.Filled(id) ?? 0;
                                avg = _nt?.AvgFillPrice(id) ?? 0;
                            }
                            string sig = $"{status}|{filled}|{avg}";
                            string prev;
                            lock (conn.OrderSig) { conn.OrderSig.TryGetValue(id, out prev); }
                            if (sig != prev)
                            {
                                lock (conn.OrderSig) { conn.OrderSig[id] = sig; }
                                conn.Send(string.Format(CultureInfo.InvariantCulture,
                                    "ORD|id={0}|status={1}|filled={2}|avg={3}", id, status, filled, avg));
                            }
                        }
                    }
                    catch (Exception ex)
                    {
                        Console.WriteLine("[NTBridge] poll error: " + ex.Message);
                    }
                }

                Thread.Sleep(_pollMs);
            }
        }

        private static long NowMs()
        {
            return (long)(DateTime.UtcNow - new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc)).TotalMilliseconds;
        }
    }
}
