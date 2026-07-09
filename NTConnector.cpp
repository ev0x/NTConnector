// ============================================================================
//  NTConnector.cpp
//
//  Sierra Chart ACSIL study that bridges Sierra Chart's native trading to
//  NinjaTrader 8 via the NinjaTrader Automated Trading Interface (ATI).
//
//  WHY A BRIDGE PROCESS:
//  ---------------------
//  Modern Sierra Chart is 64-bit and ACSIL studies are loaded *inside* the
//  64-bit Sierra Chart process. NinjaTrader's classic native ATI DLL
//  (NtDirect.dll) is 32-bit only and was discontinued (April 2023). A 64-bit
//  process cannot load a 32-bit DLL in-process, and the surviving managed
//  query API (NinjaTrader.Client.dll) is a .NET assembly that a native C++
//  study cannot host cleanly. Therefore this study does NOT talk to NT
//  directly. Instead it speaks a tiny line protocol over a localhost TCP
//  socket to a companion C# bridge process (see bridge/NTBridge.cs) which owns
//  all NinjaTrader.Client.dll interaction. The bridge sends commands to NT and
//  continuously reports order/position/account/connection status back, which
//  this study renders on the chart.
//
//  MODEL:
//  ------
//  Sierra Chart is the MASTER. You trade using Sierra's native chart/DOM order
//  entry (recommend Trade Simulation mode). This study watches Sierra's working
//  orders and position and mirrors them into NT:
//    * New Sierra working order            -> PLACE in NT
//    * Sierra order price / qty changed     -> CHANGE in NT  (drag a stop/target)
//    * Sierra order gone / flatten          -> CANCEL / CLOSE in NT
//    * Stop + target that are OCO in Sierra -> placed as an OCO pair in NT
//  Fills / status / NT position / PnL / NT-connection / bridge up-or-down are
//  reported back and shown on the chart and in the Message Log.
//
//  SAFETY: This routes live-capable trading commands. TEST THOROUGHLY in NT Sim
//  (account "Sim101") and Sierra Trade Simulation before any real account.
// ============================================================================

// Silence MSVC's C4996 deprecation warning for sscanf (used to parse an IPv4
// address). The usage is bounded and safe; no effect on the MinGW remote build.
#define _CRT_SECURE_NO_WARNINGS

// winsock2.h MUST be included before windows.h (sierrachart.h pulls in windows.h).
#include <winsock2.h>
#include <ws2tcpip.h>
#include "sierrachart.h"

#include <string>
#include <vector>
#include <deque>
#include <map>
#include <set>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cmath>

// NOTE on linking: Sierra Chart's *remote* build uses the MinGW toolchain,
// which ignores MSVC's `#pragma comment(lib, "Ws2_32.lib")` and does not
// auto-link the Winsock import library. Rather than require a custom local
// build with extra linker flags, we resolve the Winsock functions we need at
// runtime from ws2_32.dll via LoadLibrary/GetProcAddress (kernel32 is always
// linked). The winsock2.h/ws2tcpip.h headers are still included purely for the
// types/structs/constants (sockaddr_in, SOCKET, AF_INET, ...). We never call
// the Winsock functions by their bare name, so no import reference is emitted.

SCDLLName("NTConnector - NinjaTrader ATI Bridge")

// ----------------------------------------------------------------------------
//  Dynamically-loaded Winsock (avoids needing the ws2_32 import library)
// ----------------------------------------------------------------------------
namespace ws
{
	typedef int     (WINAPI *WSAStartup_t)(WORD, LPWSADATA);
	typedef int     (WINAPI *WSACleanup_t)(void);
	typedef SOCKET  (WINAPI *socket_t)(int, int, int);
	typedef int     (WINAPI *connect_t)(SOCKET, const struct sockaddr*, int);
	typedef int     (WINAPI *send_t)(SOCKET, const char*, int, int);
	typedef int     (WINAPI *recv_t)(SOCKET, char*, int, int);
	typedef int     (WINAPI *closesocket_t)(SOCKET);
	typedef int     (WINAPI *ioctlsocket_t)(SOCKET, long, u_long*);
	typedef int     (WINAPI *WSAGetLastError_t)(void);

	struct Api
	{
		HMODULE h = nullptr;
		WSAStartup_t      WSAStartup = nullptr;
		WSACleanup_t      WSACleanup = nullptr;
		socket_t          socket = nullptr;
		connect_t         connect = nullptr;
		send_t            send = nullptr;
		recv_t            recv = nullptr;
		closesocket_t     closesocket = nullptr;
		ioctlsocket_t     ioctlsocket = nullptr;
		WSAGetLastError_t WSAGetLastError = nullptr;
		bool ok = false;
	};

	inline Api& Get()
	{
		static Api g;
		static std::once_flag once;
		std::call_once(once, []()
		{
			g.h = LoadLibraryA("ws2_32.dll");
			if (!g.h)
				return;
			g.WSAStartup      = (WSAStartup_t)     GetProcAddress(g.h, "WSAStartup");
			g.WSACleanup      = (WSACleanup_t)     GetProcAddress(g.h, "WSACleanup");
			g.socket          = (socket_t)         GetProcAddress(g.h, "socket");
			g.connect         = (connect_t)        GetProcAddress(g.h, "connect");
			g.send            = (send_t)           GetProcAddress(g.h, "send");
			g.recv            = (recv_t)           GetProcAddress(g.h, "recv");
			g.closesocket     = (closesocket_t)    GetProcAddress(g.h, "closesocket");
			g.ioctlsocket     = (ioctlsocket_t)    GetProcAddress(g.h, "ioctlsocket");
			g.WSAGetLastError = (WSAGetLastError_t) GetProcAddress(g.h, "WSAGetLastError");
			g.ok = g.WSAStartup && g.WSACleanup && g.socket && g.connect && g.send
				&& g.recv && g.closesocket && g.ioctlsocket && g.WSAGetLastError;
		});
		return g;
	}

	// host-to-network short, computed locally (avoids needing htons from the lib)
	inline u_short Htons(u_short Value)
	{
		return (u_short)((Value << 8) | (Value >> 8));
	}

	// Parse a dotted IPv4 string ("127.0.0.1") into a network-order s_addr.
	// Returns false if not a valid dotted-quad (hostnames are not resolved;
	// the bridge is local, so use an IP address such as 127.0.0.1).
	inline bool ParseIPv4(const char* Str, unsigned long& NetworkOrderAddr)
	{
		unsigned int B[4] = { 0, 0, 0, 0 };
		int Count = sscanf(Str, "%u.%u.%u.%u", &B[0], &B[1], &B[2], &B[3]);
		if (Count != 4)
			return false;
		for (int i = 0; i < 4; ++i)
			if (B[i] > 255)
				return false;
		NetworkOrderAddr = (unsigned long)(B[0] | (B[1] << 8) | (B[2] << 16) | (B[3] << 24));
		return true;
	}
}

// ----------------------------------------------------------------------------
//  Small helpers
// ----------------------------------------------------------------------------
namespace
{
	typedef std::chrono::steady_clock Clock;

	long long NowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			Clock::now().time_since_epoch()).count();
	}

	// Split a protocol line "TYPE|k=v|k=v" into the type and a key->value map.
	void ParseLine(const std::string& Line, std::string& Type,
		std::map<std::string, std::string>& Fields)
	{
		Type.clear();
		Fields.clear();
		size_t Start = 0;
		bool First = true;
		while (Start <= Line.size())
		{
			size_t Bar = Line.find('|', Start);
			std::string Token = (Bar == std::string::npos)
				? Line.substr(Start) : Line.substr(Start, Bar - Start);
			if (First)
			{
				Type = Token;
				First = false;
			}
			else if (!Token.empty())
			{
				size_t Eq = Token.find('=');
				if (Eq != std::string::npos)
					Fields[Token.substr(0, Eq)] = Token.substr(Eq + 1);
				else
					Fields[Token] = "";
			}
			if (Bar == std::string::npos)
				break;
			Start = Bar + 1;
		}
	}

	std::string FmtPrice(double Value)
	{
		char Buf[64];
		// Up to 8 decimals, trailing zeros trimmed by NT/our parse; keep precise.
		snprintf(Buf, sizeof(Buf), "%.8f", Value);
		return std::string(Buf);
	}
}

// ----------------------------------------------------------------------------
//  BridgeClient: owns the TCP connection to the C# bridge on a worker thread.
//  The worker thread does ONLY socket I/O (never calls sc.* functions, which
//  are not thread-safe). The study's main thread enqueues outbound command
//  lines and drains inbound status lines / reads the latest status snapshot.
// ----------------------------------------------------------------------------
struct NTStatusSnapshot
{
	bool   BridgeConnected = false;   // TCP link to bridge is up
	bool   BridgeHealthy   = false;   // recent heartbeat received
	bool   NTConnected     = false;   // bridge reports NT ATI connected
	double NTPositionQty   = 0.0;     // signed NT market position (+long/-short)
	double NTAvgPrice      = 0.0;
	double NTRealizedPnL   = 0.0;
	double MktLast = 0.0, MktBid = 0.0, MktAsk = 0.0;
	long long LastHeartbeatMs = 0;
	// Per-order status reported by the bridge, keyed by our NT order id.
	struct OrderInfo { std::string Status; double Filled = 0; double Avg = 0; };
	std::map<std::string, OrderInfo> Orders;
};

class BridgeClient
{
public:
	BridgeClient(const std::string& Host, int Port,
		const std::string& Account, const std::string& NTSymbol)
		: m_Host(Host), m_Port(Port), m_Account(Account), m_NTSymbol(NTSymbol)
	{
		ws::Api& W = ws::Get();
		if (W.ok)
		{
			WSADATA Wsa;
			W.WSAStartup(MAKEWORD(2, 2), &Wsa);
			m_WsaStarted = true;
		}
		m_Run = true;
		m_Worker = std::thread(&BridgeClient::Run, this);
	}

	~BridgeClient()
	{
		m_Run = false;
		if (m_Worker.joinable())
			m_Worker.join();
		CloseSocket();
		if (m_WsaStarted)
			ws::Get().WSACleanup();
	}

	// Called from main thread: queue an outbound command line (no newline).
	void Send(const std::string& Line)
	{
		std::lock_guard<std::mutex> Lock(m_OutMutex);
		m_OutQueue.push_back(Line);
	}

	// Called from main thread: copy the current status snapshot.
	NTStatusSnapshot GetSnapshot()
	{
		std::lock_guard<std::mutex> Lock(m_StatusMutex);
		// Recompute health from heartbeat age each read.
		NTStatusSnapshot Copy = m_Status;
		long long Age = NowMs() - m_Status.LastHeartbeatMs;
		Copy.BridgeConnected = m_Connected.load();
		Copy.BridgeHealthy = m_Connected.load() && m_Status.LastHeartbeatMs != 0
			&& Age < m_HeartbeatTimeoutMs;
		return Copy;
	}

	void SetHeartbeatTimeout(int Seconds)
	{
		m_HeartbeatTimeoutMs = (long long)Seconds * 1000;
	}

	bool IsConnected() const { return m_Connected.load(); }

private:
	void CloseSocket()
	{
		if (m_Socket != INVALID_SOCKET)
		{
			ws::Get().closesocket(m_Socket);
			m_Socket = INVALID_SOCKET;
		}
		m_Connected = false;
	}

	bool Connect()
	{
		ws::Api& W = ws::Get();
		if (!W.ok)
			return false;

		m_Socket = W.socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (m_Socket == INVALID_SOCKET)
			return false;

		sockaddr_in Addr;
		memset(&Addr, 0, sizeof(Addr));
		Addr.sin_family = AF_INET;
		Addr.sin_port = ws::Htons((u_short)m_Port);
		unsigned long NetAddr = 0;
		if (!ws::ParseIPv4(m_Host.c_str(), NetAddr))
		{
			CloseSocket();
			return false;
		}
		Addr.sin_addr.s_addr = NetAddr;

		if (W.connect(m_Socket, (sockaddr*)&Addr, sizeof(Addr)) != 0)
		{
			CloseSocket();
			return false;
		}

		// Non-blocking so the worker loop never stalls.
		u_long NonBlocking = 1;
		W.ioctlsocket(m_Socket, FIONBIO, &NonBlocking);

		m_Connected = true;
		m_RecvBuffer.clear();

		// Identify ourselves so the bridge subscribes the right NT symbol/account.
		std::string Hello = "HELLO|account=" + m_Account
			+ "|ntsym=" + m_NTSymbol + "|proto=1";
		RawSend(Hello);
		return true;
	}

	bool RawSend(const std::string& Line)
	{
		if (m_Socket == INVALID_SOCKET)
			return false;
		ws::Api& W = ws::Get();
		std::string Wire = Line + "\n";
		size_t Sent = 0;
		while (Sent < Wire.size())
		{
			int N = W.send(m_Socket, Wire.data() + Sent, (int)(Wire.size() - Sent), 0);
			if (N == SOCKET_ERROR)
			{
				int Err = W.WSAGetLastError();
				if (Err == WSAEWOULDBLOCK)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
					continue;
				}
				return false;
			}
			Sent += N;
		}
		return true;
	}

	void Run()
	{
		long long LastReconnectMs = 0;
		long long LastPingMs = 0;
		while (m_Run.load())
		{
			if (!m_Connected.load())
			{
				long long Now = NowMs();
				if (Now - LastReconnectMs >= 1000) // retry once per second
				{
					LastReconnectMs = Now;
					Connect();
				}
				if (!m_Connected.load())
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
					continue;
				}
			}

			// Flush outbound queue.
			{
				std::deque<std::string> Pending;
				{
					std::lock_guard<std::mutex> Lock(m_OutMutex);
					Pending.swap(m_OutQueue);
				}
				for (const std::string& Line : Pending)
				{
					if (!RawSend(Line))
					{
						CloseSocket();
						break;
					}
				}
			}
			if (!m_Connected.load())
				continue;

			// Periodic ping to keep link warm and detect death quickly.
			long long Now = NowMs();
			if (Now - LastPingMs >= 1000)
			{
				LastPingMs = Now;
				if (!RawSend("PING"))
				{
					CloseSocket();
					continue;
				}
			}

			// Drain inbound data.
			char Buf[4096];
			int N = ws::Get().recv(m_Socket, Buf, sizeof(Buf), 0);
			if (N > 0)
			{
				m_RecvBuffer.append(Buf, N);
				size_t Pos;
				while ((Pos = m_RecvBuffer.find('\n')) != std::string::npos)
				{
					std::string Line = m_RecvBuffer.substr(0, Pos);
					m_RecvBuffer.erase(0, Pos + 1);
					if (!Line.empty() && Line.back() == '\r')
						Line.pop_back();
					if (!Line.empty())
						HandleInbound(Line);
				}
			}
			else if (N == 0)
			{
				CloseSocket(); // peer closed
				continue;
			}
			else
			{
				int Err = ws::Get().WSAGetLastError();
				if (Err != WSAEWOULDBLOCK)
				{
					CloseSocket();
					continue;
				}
			}

			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	}

	void HandleInbound(const std::string& Line)
	{
		std::string Type;
		std::map<std::string, std::string> F;
		ParseLine(Line, Type, F);

		std::lock_guard<std::mutex> Lock(m_StatusMutex);

		auto GetD = [&](const char* K, double Def) -> double {
			auto It = F.find(K);
			return It == F.end() ? Def : atof(It->second.c_str());
		};

		if (Type == "HB")
		{
			m_Status.LastHeartbeatMs = NowMs();
			if (F.count("ntup"))
				m_Status.NTConnected = (F["ntup"] == "1");
		}
		else if (Type == "NTCONN")
		{
			m_Status.NTConnected = (F.count("connected") && F["connected"] == "1");
		}
		else if (Type == "POS")
		{
			m_Status.NTPositionQty = GetD("qty", 0);
			m_Status.NTAvgPrice = GetD("avg", 0);
		}
		else if (Type == "ACCT")
		{
			m_Status.NTRealizedPnL = GetD("rpnl", 0);
		}
		else if (Type == "MKT")
		{
			m_Status.MktLast = GetD("last", m_Status.MktLast);
			m_Status.MktBid = GetD("bid", m_Status.MktBid);
			m_Status.MktAsk = GetD("ask", m_Status.MktAsk);
		}
		else if (Type == "ORD")
		{
			auto It = F.find("id");
			if (It != F.end())
			{
				NTStatusSnapshot::OrderInfo& O = m_Status.Orders[It->second];
				if (F.count("status")) O.Status = F["status"];
				O.Filled = GetD("filled", O.Filled);
				O.Avg = GetD("avg", O.Avg);
				// Record events for the main thread to log.
				m_Events.push_back("NT order " + It->second + ": " + O.Status
					+ " filled=" + F["filled"]);
			}
		}
		else if (Type == "ACK")
		{
			m_Events.push_back("Bridge ACK " + F["id"] + " rc=" + F["rc"]);
		}
		else if (Type == "ERR")
		{
			m_Events.push_back("Bridge ERROR: " + F["msg"]);
		}
	}

public:
	// Main thread drains human-readable events to push into the SC Message Log.
	std::vector<std::string> DrainEvents()
	{
		std::lock_guard<std::mutex> Lock(m_StatusMutex);
		std::vector<std::string> Out;
		Out.swap(m_Events);
		return Out;
	}

private:
	std::string m_Host;
	int m_Port;
	std::string m_Account;
	std::string m_NTSymbol;

	SOCKET m_Socket = INVALID_SOCKET;
	bool m_WsaStarted = false;
	std::atomic<bool> m_Connected{ false };
	std::atomic<bool> m_Run{ false };
	std::thread m_Worker;
	std::string m_RecvBuffer;

	std::mutex m_OutMutex;
	std::deque<std::string> m_OutQueue;

	std::mutex m_StatusMutex;
	NTStatusSnapshot m_Status;
	std::vector<std::string> m_Events;
	long long m_HeartbeatTimeoutMs = 5000;
};

// ----------------------------------------------------------------------------
//  Per-study persistent state (what we have mirrored into NT).
// ----------------------------------------------------------------------------
struct MirrorOrder
{
	std::string Action;   // BUY / SELL
	double Qty = 0;
	std::string Type;     // LIMIT / STOPMARKET / STOPLIMIT / MARKET
	double Limit = 0;
	double Stop = 0;
	std::string Tif;      // DAY / GTC
	std::string Oco;
	bool Attached = false; // true = SL/TP child order; false = entry order
};

struct StudyState
{
	BridgeClient* Client = nullptr;
	std::map<std::string, MirrorOrder> Sent; // ntId -> last params we sent to NT
	bool WasFlat = true;
	long long LastCloseSentMs = 0;
	long long FlatSinceMs = 0;               // when Sierra most recently became flat (0 = not flat)
	bool FlattenArmed = false;               // a real Sierra->flat transition is pending propagation to NT
	long long FlattenDeadlineMs = 0;         // bounded retry deadline for the active flatten campaign (0 = not started)
	long long LastMarketMs = 0;              // throttle position-sync market orders
	std::set<std::string> EntryIds;          // NT ids of entry orders we placed
	std::set<std::string> ExitIds;           // NT ids of exit (SL/TP) orders we placed
	bool NTExitedAhead = false;              // NT filled an exit before Sierra did: wait for Sierra, don't re-enter
	std::string LastConfigKey;               // detect input changes that need reconnect
	std::string DebugSig;                    // last logged scan snapshot (throttle)
	std::string LastScposSig;                // last SCPOS levels sent (throttle)
};

// Persistent storage keys (arbitrary unique ints).
static const int KEY_STATE_PTR = 71001;

// Map a Sierra order to NT order parameters. Returns false if it should not be
// mirrored (unsupported / non-working type).
//   SLAsStopLimit : send plain stop orders to NT as STOPLIMIT (caps slippage on
//                   deep-liquidity instruments such as FGBL).
//   TickSize      : instrument tick size, used to offset the stop-limit price.
//   SLOffsetTicks : how many ticks past the stop trigger to place the limit, on
//                   the fill side, so the protective stop still executes.
static bool MapSierraOrderToNT(const s_SCTradeOrder& O, MirrorOrder& M,
	bool SLAsStopLimit, double TickSize, int SLOffsetTicks)
{
	M.Action = (O.BuySell == BSE_BUY) ? "BUY" : "SELL";
	M.Qty = O.OrderQuantity;
	M.Limit = 0;
	M.Stop = 0;

	switch (O.OrderTypeAsInt)
	{
	case SCT_ORDERTYPE_MARKET:
		M.Type = "MARKET";
		break;
	case SCT_ORDERTYPE_LIMIT:
	case SCT_ORDERTYPE_LIMIT_CHASE:
	case SCT_ORDERTYPE_LIMIT_TOUCH_CHASE:
	case SCT_ORDERTYPE_MARKET_IF_TOUCHED:
		M.Type = "LIMIT";
		M.Limit = O.Price1;
		break;
	case SCT_ORDERTYPE_STOP:
	case SCT_ORDERTYPE_TRAILING_STOP:
	case SCT_ORDERTYPE_STEP_TRAILING_STOP:
		M.Stop = O.Price1;          // Sierra: Price1 = stop trigger price
		if (SLAsStopLimit)
		{
			M.Type = "STOPLIMIT";
			double Off = (double)SLOffsetTicks * (TickSize > 0.0 ? TickSize : 0.0);
			// Place the limit on the side the order fills toward, so a triggered
			// protective stop still executes: a SELL stop fills downward (limit
			// below trigger), a BUY stop fills upward (limit above trigger).
			M.Limit = (O.BuySell == BSE_SELL) ? (O.Price1 - Off) : (O.Price1 + Off);
		}
		else
		{
			M.Type = "STOPMARKET";
		}
		break;
	case SCT_ORDERTYPE_STOP_LIMIT:
	case SCT_ORDERTYPE_TRAILING_STOP_LIMIT:
		M.Type = "STOPLIMIT";
		M.Stop = O.Price1;          // Sierra: Price1 = stop price
		M.Limit = O.Price2;         // Sierra: Price2 = limit price
		break;
	default:
		return false;               // unsupported order type -> do not mirror
	}

	M.Tif = (O.TimeInForce == SCT_TIF_GTC) ? "GTC" : "DAY";

	// OCO grouping: Sierra's attached stop+target reference each other.
	M.Oco.clear();
	if (O.OCOSiblingInternalOrderID != 0)
	{
		uint32_t A = O.InternalOrderID;
		uint32_t B = O.OCOSiblingInternalOrderID;
		uint32_t Lo = A < B ? A : B;
		char Buf[32];
		snprintf(Buf, sizeof(Buf), "OCO%u", Lo);
		M.Oco = Buf;
	}
	return true;
}

static bool OrdersDiffer(const MirrorOrder& A, const MirrorOrder& B)
{
	const double Eps = 1e-9;
	return A.Action != B.Action
		|| A.Type != B.Type
		|| A.Tif != B.Tif
		|| A.Oco != B.Oco
		|| (A.Qty != B.Qty)
		|| (A.Limit < B.Limit - Eps || A.Limit > B.Limit + Eps)
		|| (A.Stop < B.Stop - Eps || A.Stop > B.Stop + Eps);
}

// ============================================================================
//  The study
// ============================================================================
SCSFExport scsf_NTConnector(SCStudyInterfaceRef sc)
{
	SCSubgraphRef StatusText = sc.Subgraph[0];
	SCSubgraphRef NTPos      = sc.Subgraph[1];

	SCInputRef In_Enabled       = sc.Input[0];
	SCInputRef In_SierraSymbol  = sc.Input[1];
	SCInputRef In_NTSymbol      = sc.Input[2];
	SCInputRef In_NTAccount     = sc.Input[3];
	SCInputRef In_BridgeHost    = sc.Input[4];
	SCInputRef In_BridgePort    = sc.Input[5];
	SCInputRef In_MirrorSimOnly = sc.Input[6];
	SCInputRef In_FlattenSync   = sc.Input[7];
	SCInputRef In_HBTimeoutSec  = sc.Input[8];
	SCInputRef In_ShowText      = sc.Input[9];
	SCInputRef In_Debug         = sc.Input[10];
	SCInputRef In_SLStopLimit   = sc.Input[11];
	SCInputRef In_SLOffsetTicks = sc.Input[12];
	SCInputRef In_GateOnNTFill  = sc.Input[13];
	SCInputRef In_MirrorPosition = sc.Input[14];

	if (sc.SetDefaults)
	{
		sc.GraphName = "NTConnector - NinjaTrader ATI Bridge";
		sc.GraphRegion = 0;
		sc.AutoLoop = 0;          // we manage our own logic; not a per-bar study
		sc.UpdateAlways = 1;      // get called frequently even without new ticks
		sc.GraphDrawType = GDT_CUSTOM;

		StatusText.Name = "Status Text";
		StatusText.DrawStyle = DRAWSTYLE_IGNORE;
		StatusText.PrimaryColor = RGB(235, 235, 235);
		StatusText.LineWidth = 10; // used as font size by the text helper

		NTPos.Name = "NT Position Qty";
		NTPos.DrawStyle = DRAWSTYLE_IGNORE;
		NTPos.PrimaryColor = RGB(0, 200, 255);

		In_Enabled.Name = "Enabled (send to NinjaTrader)";
		In_Enabled.SetYesNo(0); // default OFF for safety

		In_SierraSymbol.Name = "Sierra Symbol (blank = this chart's symbol)";
		In_SierraSymbol.SetString("");

		In_NTSymbol.Name = "NinjaTrader Symbol (e.g. ES 09-26)";
		In_NTSymbol.SetString("ES 09-26");

		In_NTAccount.Name = "NinjaTrader Account";
		In_NTAccount.SetString("Sim101");

		In_BridgeHost.Name = "Bridge Host";
		In_BridgeHost.SetString("127.0.0.1");

		In_BridgePort.Name = "Bridge TCP Port";
		In_BridgePort.SetInt(36999);
		In_BridgePort.SetIntLimits(1, 65535);

		In_MirrorSimOnly.Name = "Mirror only Simulated Sierra orders";
		In_MirrorSimOnly.SetYesNo(1);

		In_FlattenSync.Name = "Close NT position when Sierra goes flat";
		In_FlattenSync.SetYesNo(1);

		In_HBTimeoutSec.Name = "Bridge heartbeat timeout (seconds)";
		In_HBTimeoutSec.SetInt(5);
		In_HBTimeoutSec.SetIntLimits(2, 60);

		In_ShowText.Name = "Show status text on chart";
		In_ShowText.SetYesNo(1);

		In_Debug.Name = "Debug: log order scan to Message Log";
		In_Debug.SetYesNo(0);

		In_SLStopLimit.Name = "Send Stop-Loss as Stop-Limit (vs Stop-Market)";
		In_SLStopLimit.SetYesNo(1);

		In_SLOffsetTicks.Name = "Stop-Limit offset (ticks past trigger)";
		In_SLOffsetTicks.SetInt(2);
		In_SLOffsetTicks.SetIntLimits(0, 1000);

		In_GateOnNTFill.Name = "Send SL/TP only after NT entry fills";
		In_GateOnNTFill.SetYesNo(1);

		In_MirrorPosition.Name = "Mirror market/position entries to NT (market order)";
		In_MirrorPosition.SetYesNo(1);

		return;
	}

	StudyState*& State = reinterpret_cast<StudyState*&>(sc.GetPersistentPointer(KEY_STATE_PTR));

	// ----- Teardown -----
	if (sc.LastCallToFunction)
	{
		if (State)
		{
			delete State->Client;        // stops worker thread, closes socket
			delete State;
			State = nullptr;
		}
		// Allow the text helper to delete its drawing.
		if (In_ShowText.GetYesNo())
			sc.AddAndManageSingleTextUserDrawnDrawingForStudy(sc, 0, 3, 95, StatusText, 1, "", 1, 1);
		return;
	}

	// ----- Build config key; (re)create client if config changed -----
	SCString SierraSymbol = In_SierraSymbol.GetString();
	if (SierraSymbol.GetLength() == 0)
		SierraSymbol = sc.Symbol;

	std::string ConfigKey = std::string(In_BridgeHost.GetString()) + ":"
		+ std::to_string(In_BridgePort.GetInt()) + "|"
		+ In_NTAccount.GetString() + "|" + In_NTSymbol.GetString();

	if (State == nullptr)
	{
		State = new StudyState();
		State->LastConfigKey = "";
	}

	if (State->LastConfigKey != ConfigKey)
	{
		if (State->Client)
		{
			delete State->Client;
			State->Client = nullptr;
		}
		State->Sent.clear();
		State->Client = new BridgeClient(
			In_BridgeHost.GetString(), In_BridgePort.GetInt(),
			In_NTAccount.GetString(), In_NTSymbol.GetString());
		State->LastConfigKey = ConfigKey;
	}

	BridgeClient* Client = State->Client;
	Client->SetHeartbeatTimeout(In_HBTimeoutSec.GetInt());

	// ----- Push any bridge events to the Message Log -----
	for (const std::string& Ev : Client->DrainEvents())
		sc.AddMessageToLog(Ev.c_str(), 0);

	NTStatusSnapshot Snap = Client->GetSnapshot();

	// ===== Reconciliation: mirror Sierra working orders into NT =====
	bool Enabled = In_Enabled.GetYesNo() != 0;
	bool MirrorSimOnly = In_MirrorSimOnly.GetYesNo() != 0;
	bool SLAsStopLimit = In_SLStopLimit.GetYesNo() != 0;
	int  SLOffsetTicks = In_SLOffsetTicks.GetInt();
	bool GateOnNTFill = In_GateOnNTFill.GetYesNo() != 0;
	bool MirrorPosition = In_MirrorPosition.GetYesNo() != 0;

	// 1) Collect current desired NT orders from Sierra's working orders.
	//    The scan always runs (even when disabled) so debug logging works; the
	//    order is only added to Desired when Enabled.
	bool DebugOn = In_Debug.GetYesNo() != 0;
	std::map<std::string, MirrorOrder> Desired;
	double SLPrice = 0.0, TPPrice = 0.0; // captured for monitor reporting (SCPOS)

	SCString Debug;
	if (DebugOn)
		Debug.Format("NTConnector scan: SierraSymbol='%s' chartSymbol='%s' MirrorSimOnly=%d Enabled=%d\n",
			SierraSymbol.GetChars(), sc.Symbol.GetChars(), MirrorSimOnly ? 1 : 0, Enabled ? 1 : 0);

	// Sierra net position. Fetched before the scan so an order's exit-vs-entry
	// role can be judged by side-vs-position, and reused by flatten/position-
	// sync below.
	s_SCPositionData Pos;
	sc.GetTradePosition(Pos);
	double SierraPos = Pos.PositionQuantity;

	{
		s_SCTradeOrder Order;
		int Index = 0;
		int OrdersSeen = 0;
		while (sc.GetOrderByIndex(Index, Order) != SCTRADING_ORDER_ERROR)
		{
			++Index;
			++OrdersSeen;

			// Classify exit (position-reducing bracket leg) vs entry. Do NOT rely
			// on IsAttachedOrder() alone (ParentInternalOrderID != 0): Sierra zeroes
			// the parent link once the entry fills, after which a released SL/TP
			// looks like a resting entry - which bypasses the NT-fill gate AND trips
			// the HasRestingEntry guard, suppressing the position-sync market order.
			// The OCO sibling link survives the fill; side-vs-position is a backstop.
			bool IsExit = Order.IsAttachedOrder()
				|| Order.OCOSiblingInternalOrderID != 0
				|| (SierraPos > 0 && Order.BuySell == BSE_SELL)
				|| (SierraPos < 0 && Order.BuySell == BSE_BUY);

			const char* Reason = nullptr;
			bool Working = Order.IsWorking();
			if (!Working)
				Reason = "skip:not-working";
			else if (Order.Symbol != SierraSymbol)
				Reason = "skip:symbol-mismatch";
			else if (MirrorSimOnly && Order.IsSimulated == 0)
				Reason = "skip:not-simulated";

			// Capture SL/TP prices for the monitor (independent of mirroring or
			// gating, so they show even before the NT entry fills).
			if (Working && Order.Symbol == SierraSymbol && IsExit)
			{
				int t = Order.OrderTypeAsInt;
				bool IsStop = (t == SCT_ORDERTYPE_STOP || t == SCT_ORDERTYPE_STOP_LIMIT
					|| t == SCT_ORDERTYPE_TRAILING_STOP || t == SCT_ORDERTYPE_TRAILING_STOP_LIMIT
					|| t == SCT_ORDERTYPE_STEP_TRAILING_STOP);
				bool IsLimit = (t == SCT_ORDERTYPE_LIMIT || t == SCT_ORDERTYPE_LIMIT_CHASE
					|| t == SCT_ORDERTYPE_LIMIT_TOUCH_CHASE || t == SCT_ORDERTYPE_MARKET_IF_TOUCHED);
				if (IsStop) SLPrice = Order.Price1;
				else if (IsLimit) TPPrice = Order.Price1;
			}

			MirrorOrder M;
			if (Reason == nullptr && !MapSierraOrderToNT(Order, M, SLAsStopLimit, sc.TickSize, SLOffsetTicks))
				Reason = "skip:unsupported-type";

			// A just-arrived working order can be seen before Sierra has populated
			// its OrderQuantity, reading as 0. Never forward a zero-qty PLACE/CHANGE
			// (NT rejects qty<=0, and it would land in Sent and later be CANCELled);
			// skip it and pick it up on a later scan once the real qty is set.
			if (Reason == nullptr && M.Qty <= 0.0)
				Reason = "skip:qty-not-ready";

			// NT-position gating: do not place attached exit orders (SL/TP) in NT
			// until NT actually holds a position (entry filled, whether the entry
			// was a mirrored resting order or a position-sync market order). This
			// prevents a resting stop/limit from opening an unintended position
			// when fills are not perfectly aligned.
			if (Reason == nullptr && GateOnNTFill && IsExit
				&& Snap.NTPositionQty == 0.0)
			{
				Reason = "skip:awaiting-NT-position";
			}

			if (Reason == nullptr)
				M.Attached = IsExit;

			if (DebugOn)
			{
				SCString Line;
				Line.Format("  ord#%u sym='%s' typeInt=%d working=%d sim=%d BS=%d P1=%g P2=%g -> %s\n",
					Order.InternalOrderID, Order.Symbol.GetChars(), Order.OrderTypeAsInt,
					Working ? 1 : 0, Order.IsSimulated, (int)Order.BuySell,
					Order.Price1, Order.Price2, Reason ? Reason : "MIRROR");
				Debug += Line;
			}

			if (Reason != nullptr || !Enabled)
				continue;

			char IdBuf[32];
			snprintf(IdBuf, sizeof(IdBuf), "SC%u", Order.InternalOrderID);
			Desired[IdBuf] = M;
		}

		if (DebugOn)
		{
			SCString Tail;
			Tail.Format("  totalOrdersSeen=%d  mirrored=%d", OrdersSeen, (int)Desired.size());
			Debug += Tail;
		}
	}

	// Throttle debug output: only log when the scan result changes.
	if (DebugOn)
	{
		std::string Sig = Debug.GetChars();
		if (Sig != State->DebugSig)
		{
			State->DebugSig = Sig;
			sc.AddMessageToLog(Debug, 0);
		}
	}

	// If NT filled one of our exit (SL/TP) orders before Sierra filled its own
	// (NT is real / faster; the Sierra master here is sim), NT goes flat while
	// Sierra still shows the position. Latch that so position-sync (below) does
	// NOT re-enter NT into a position Sierra is about to close - otherwise it
	// churns market-entry/exit round-trips until Sierra catches up. Cleared once
	// Sierra is flat too (the mismatch is resolved).
	if (SierraPos == 0.0)
		State->NTExitedAhead = false;
	else
	{
		for (const std::string& ExId : State->ExitIds)
		{
			auto OIt = Snap.Orders.find(ExId);
			if (OIt != Snap.Orders.end() && OIt->second.Status.find("Filled") != std::string::npos)
			{
				if (!State->NTExitedAhead)
				{
					SCString Note;
					Note.Format("NTConnector: NT filled exit %s (%s) ahead of Sierra - "
						"holding, will not re-enter until Sierra flattens.",
						ExId.c_str(), OIt->second.Status.c_str());
					sc.AddMessageToLog(Note, 0);
				}
				State->NTExitedAhead = true;
				break;
			}
		}
	}

	// 2) PLACE new / CHANGE modified orders.
	if (Enabled && Client->IsConnected())
	{
		for (const auto& Pair : Desired)
		{
			const std::string& Id = Pair.first;
			const MirrorOrder& M = Pair.second;
			auto It = State->Sent.find(Id);
			if (It == State->Sent.end())
			{
				std::string Cmd = "PLACE|id=" + Id
					+ "|action=" + M.Action
					+ "|qty=" + std::to_string((long long)M.Qty)
					+ "|type=" + M.Type
					+ "|limit=" + FmtPrice(M.Limit)
					+ "|stop=" + FmtPrice(M.Stop)
					+ "|tif=" + M.Tif
					+ "|oco=" + M.Oco;
				Client->Send(Cmd);
				State->Sent[Id] = M;
				if (!M.Attached)
					State->EntryIds.insert(Id); // track resting entry orders
				else
					State->ExitIds.insert(Id);  // track exit (SL/TP) orders
			}
			else if (OrdersDiffer(M, It->second))
			{
				std::string Cmd = "CHANGE|id=" + Id
					+ "|qty=" + std::to_string((long long)M.Qty)
					+ "|limit=" + FmtPrice(M.Limit)
					+ "|stop=" + FmtPrice(M.Stop);
				Client->Send(Cmd);
				It->second = M;
			}
		}

		// 3) CANCEL orders we placed that are no longer desired.
		for (auto It = State->Sent.begin(); It != State->Sent.end(); )
		{
			if (Desired.find(It->first) == Desired.end())
			{
				Client->Send("CANCEL|id=" + It->first);
				State->EntryIds.erase(It->first);
				State->ExitIds.erase(It->first);
				It = State->Sent.erase(It);
			}
			else
			{
				++It;
			}
		}
	}

	// 3b) Position sync for MARKET entries.
	//     A market order fills instantly in Sierra and never appears as a
	//     working order, so it is not mirrored above. Detect the resulting
	//     position and send NT a MARKET order to match. This only ADDS toward
	//     Sierra's position (entries / scale-ins); exits and flatten are handled
	//     by the OCO/CLOSE paths. It is suppressed whenever a resting entry order
	//     exists (in Sierra, or still working in NT) so it can never double up
	//     with order-mirroring.
	if (Enabled && MirrorPosition && Client->IsConnected())
	{
		bool HasRestingEntry = false;
		for (const auto& Pair : Desired)
			if (!Pair.second.Attached && Pair.second.Type != "MARKET")
				HasRestingEntry = true;

		// Any entry order we placed still working (not terminal) in NT?
		bool PendingNTEntry = false;
		for (auto It = State->EntryIds.begin(); It != State->EntryIds.end(); )
		{
			auto OIt = Snap.Orders.find(*It);
			const std::string Status = (OIt != Snap.Orders.end()) ? OIt->second.Status : "";
			bool Terminal = (Status.find("Filled") != std::string::npos && Status.find("Part") == std::string::npos)
				|| Status.find("Cancel") != std::string::npos
				|| Status.find("Reject") != std::string::npos;
			if (Terminal)
			{
				It = State->EntryIds.erase(It); // stop tracking; it won't add more
			}
			else
			{
				PendingNTEntry = true;          // could still fill -> don't market
				++It;
			}
		}

		double NTPos = Snap.NTPositionQty;
		double Delta = SierraPos - NTPos;
		bool SameDirection = (NTPos == 0.0) || ((SierraPos > 0) == (NTPos > 0));
		bool Adding = (std::fabs(SierraPos) > std::fabs(NTPos) + 1e-9) && SameDirection;

		if (!HasRestingEntry && !PendingNTEntry && !State->NTExitedAhead
			&& Adding && std::fabs(Delta) >= 1.0
			&& (NowMs() - State->LastMarketMs > 2000))
		{
			int Qty = (int)std::llround(std::fabs(Delta));
			std::string Action = (Delta > 0) ? "BUY" : "SELL";
			std::string Id = "SCMKT" + std::to_string(NowMs());
			Client->Send("PLACE|id=" + Id
				+ "|action=" + Action
				+ "|qty=" + std::to_string(Qty)
				+ "|type=MARKET|limit=0|stop=0|tif=DAY|oco=");
			State->LastMarketMs = NowMs();
			if (DebugOn)
			{
				SCString L;
				L.Format("NTConnector: position-sync MARKET %s %d (SierraPos=%g NTPos=%g)",
					Action.c_str(), Qty, SierraPos, NTPos);
				sc.AddMessageToLog(L, 0);
			}
		}
	}

	// 4) Flatten sync: propagate a *Sierra flatten* to NT. Fire only when Sierra
	//    genuinely transitions from holding a position / working orders to flat
	//    (i.e. you closed out in Sierra), after a short grace period, then retry
	//    CLOSE for a bounded window until NT is flat. We deliberately do NOT
	//    continuously police NT to match a flat Sierra: that would close a
	//    position Sierra never had - a manual NT trade, or an NT (real) fill whose
	//    Sierra (sim) order has not filled yet - which is exactly what must be left
	//    alone. A momentary flat (order briefly out of the scan) is absorbed by the
	//    grace period, and the campaign self-disarms once NT is flat or the window
	//    elapses so it can never perpetually re-close later positions.
	const long long FlattenGraceMs = 2000;         // Sierra must stay flat this long first
	const long long FlattenRetryWindowMs = 15000;  // keep retrying CLOSE at most this long
	const long long FlattenRetryEveryMs = 3000;

	bool SierraFlat = (SierraPos == 0) && Desired.empty();
	long long NowFlat = NowMs();

	if (!SierraFlat)
	{
		// Sierra holds a position or working orders: nothing to flatten. Any later
		// flatten re-arms on the transition to flat below.
		State->FlatSinceMs = 0;
		State->FlattenArmed = false;
		State->FlattenDeadlineMs = 0;
	}
	else
	{
		if (State->FlatSinceMs == 0)
		{
			State->FlatSinceMs = NowFlat;
			// Arm only on a real transition (previous scan was not flat), so an
			// already-flat Sierra never closes a position it never opened.
			if (!State->WasFlat)
				State->FlattenArmed = true;
		}

		if (Enabled && In_FlattenSync.GetYesNo() && Client->IsConnected()
			&& State->FlattenArmed && (NowFlat - State->FlatSinceMs) >= FlattenGraceMs)
		{
			bool FirstShot = (State->FlattenDeadlineMs == 0);
			if (FirstShot)
				State->FlattenDeadlineMs = NowFlat + FlattenRetryWindowMs;

			if (Snap.NTPositionQty == 0.0 || NowFlat > State->FlattenDeadlineMs)
			{
				State->FlattenArmed = false;   // NT is flat, or window elapsed: done.
			}
			else if (FirstShot || (NowFlat - State->LastCloseSentMs > FlattenRetryEveryMs))
			{
				Client->Send("CLOSE");
				State->LastCloseSentMs = NowFlat;
			}
		}
	}
	State->WasFlat = SierraFlat;

	// 5) Report position levels to the bridge for LAN monitors (entry avg,
	//    open PnL, SL/TP prices, side, and display precision). These come from
	//    Sierra (the master) because NT's ATI cannot return order prices or the
	//    position average. The bridge relays this to monitor clients.
	if (Client->IsConnected())
	{
		// Decimal places from tick size (e.g. 0.00005 -> 5, 0.25 -> 2, 0.01 -> 2).
		// Use an absolute tolerance to absorb float drift from repeated *10.
		int Dec = 0;
		for (int d = 0; d < 12; ++d)
		{
			double R = sc.TickSize * std::pow(10.0, d);
			if (std::fabs(R - std::floor(R + 0.5)) < 1e-6) { Dec = d; break; }
		}

		const char* Side = (SierraPos > 0) ? "LONG" : (SierraPos < 0) ? "SHORT" : "FLAT";
		SCString Scpos;
		Scpos.Format("SCPOS|qty=%g|avg=%s|opnl=%.2f|sl=%s|tp=%s|side=%s|dec=%d|tick=%s",
			SierraPos, FmtPrice(Pos.AveragePrice).c_str(), Pos.OpenProfitLoss,
			FmtPrice(SLPrice).c_str(), FmtPrice(TPPrice).c_str(), Side, Dec,
			FmtPrice(sc.TickSize).c_str());

		std::string Sig = Scpos.GetChars();
		if (Sig != State->LastScposSig)
		{
			State->LastScposSig = Sig;
			Client->Send(Sig);
		}
	}

	// ===== Render status =====
	NTPos[sc.ArraySize > 0 ? sc.ArraySize - 1 : 0] = (float)Snap.NTPositionQty;

	if (In_ShowText.GetYesNo())
	{
		SCString Txt;
		const char* BridgeStr = !Snap.BridgeConnected ? "DISCONNECTED"
			: (Snap.BridgeHealthy ? "UP" : "STALLED");
		const char* NTStr = Snap.NTConnected ? "CONNECTED" : "NOT CONNECTED";

		Txt.Format(
			"NTConnector  [%s]\n"
			"Bridge: %s   NT: %s\n"
			"NT Pos: %g @ %g   RPnL: %.2f\n"
			"NT Last/Bid/Ask: %g / %g / %g\n"
			"Mirrored orders: %d",
			Enabled ? "ENABLED" : "DISABLED (not sending)",
			BridgeStr, NTStr,
			Snap.NTPositionQty, Snap.NTAvgPrice, Snap.NTRealizedPnL,
			Snap.MktLast, Snap.MktBid, Snap.MktAsk,
			(int)State->Sent.size());

		// Color the text by health.
		if (!Snap.BridgeConnected || !Snap.BridgeHealthy)
			StatusText.PrimaryColor = RGB(255, 80, 80);     // red: bridge problem
		else if (!Snap.NTConnected)
			StatusText.PrimaryColor = RGB(255, 200, 0);     // amber: NT not connected
		else
			StatusText.PrimaryColor = RGB(120, 230, 120);   // green: healthy

		sc.AddAndManageSingleTextUserDrawnDrawingForStudy(
			sc, 0, 3 /*horiz %*/, 95 /*vert %*/, StatusText, 1 /*transparent bg*/,
			Txt, 1 /*above price graph*/, 1 /*lock*/, 0);
	}

	// Alert (once per transition) if the bridge falls over while enabled.
	int& AlertedDown = sc.GetPersistentInt(KEY_STATE_PTR + 1);
	bool ProblemNow = Enabled && (!Snap.BridgeConnected || !Snap.BridgeHealthy);
	if (ProblemNow && !AlertedDown)
	{
		sc.AddMessageToLog("NTConnector: BRIDGE DOWN/STALLED - orders are NOT reaching NinjaTrader!", 1);
		AlertedDown = 1;
	}
	else if (!ProblemNow && AlertedDown)
	{
		sc.AddMessageToLog("NTConnector: bridge link restored.", 0);
		AlertedDown = 0;
	}
}
