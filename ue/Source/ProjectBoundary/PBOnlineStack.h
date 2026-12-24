// bp-a r42 (round42): client online-stack minimal login chain port -- the metaserver-v1 audit's
// biggest client-side gap (gap_audit.md §5.3): parse -LogicServerURL -> HTTP /connectServer ->
// gate 6969 handshake (protobuf, 4-byte big-endian length framing) -> 15s QueryPresence heartbeat
// -> main-menu RPC batch -> StartUnityMatchmaking (Payload.MatchmakingRequestorUserId required).
//
// Wire truth = metaserver/test/e2e-probe.js (the probe speaks exactly what the client speaks):
//   RequestWrapper {int32 MessageId=1; string RPCPath=2; optional bytes Message=3;}
//   ResponseWrapper {int32 MessageId=1; string RPCPath=2; int32 ErrorCode=3; bytes Message=4;}
//   frame = uint32 BE length + wrapper bytes. Handshake = frame(1, gateToken) echoed verbatim.
// Class surface truth = sdk_schema.json (the 5 game online classes carry no functions -- only
// UPROPERTY/delegates) -> PBGenerated.h shells get the SDK delegate/prop surface + the port's own
// chain entry points (PBOnline* prefix, documented port-invented).
#pragma once

#include "CoreMinimal.h"
#include "HAL/Runnable.h"

// ---- minimal protobuf wire writer (field numbers from metaserver/game/proto) ----
namespace PBOnlineProto
{
	void WriteVarint(TArray<uint8>& Out, uint64 Value);
	void WriteTag(TArray<uint8>& Out, uint32 Field, uint8 WireType);
	void WriteString(TArray<uint8>& Out, uint32 Field, const FString& Value);
	void WriteBytesField(TArray<uint8>& Out, uint32 Field, const TArray<uint8>& Value);

	// RequestWrapper {1:int32 MessageId, 2:string RPCPath, 3:optional bytes Message}
	TArray<uint8> EncodeRequest(int32 MessageId, const FString& RPCPath, const TArray<uint8>* Message);
	// ResponseWrapper decode: returns false on malformed frames. Unconsumed trailing bytes ignored.
	// OutJsonMessage (optional): field 4 as string -- the JSON pushes use JSONResponseWrapper
	// {1:MessageId, 2:RPCPath, 3:ErrorCode, 4:JSONMessage}; same field number 4, string payload.
	bool DecodeResponse(const uint8* Data, int32 Size, int32& OutMessageId, FString& OutRPCPath, int32& OutErrorCode,
		FString* OutJsonMessage = nullptr, TArray<uint8>* OutMessageBytes = nullptr);

	// typed request bodies (proto3: default-valued fields omitted)
	TArray<uint8> EncodeSetPartyPresence(const FString& Presence);                    // {1:string Presence}
	TArray<uint8> EncodeQueryNotification(const FString& Platform, const FString& LanguageCode); // {1,2}
	TArray<uint8> EncodeStartMatchmaking(const FString& RequestorUserId, const FString& GameMode); // {1:Payload{1},2:string}
	// matchmaking_ext.proto QueryUnityMatchmakingReq/StopUnityMatchmakingReq: the proto NAMES are
	// reversed vs the wire semantics the server decodes (ready-room.cjs LocalTicketRequest): field 1
	// carries the USER id (steamid), field 2 the TICKET id (uuid). Both encoders follow the wire truth.
	TArray<uint8> EncodeQueryUnityMatchmaking(const FString& UserId, const FString& TicketId);
	TArray<uint8> EncodeStopUnityMatchmaking(const FString& UserId, const FString& TicketId);
}

// ---- blocking minimal HTTP over ISocketSubsystem (fixed Node server; no HTTP module dep) ----
namespace PBOnlineHttp
{
	// GET/POST a small JSON payload; returns true on HTTP 200 and fills OutBody with the response body.
	bool Request(const FString& Host, uint16 Port, const TCHAR* Verb, const TCHAR* PathAndQuery,
		const FString& Body, double TimeoutSeconds, FString& OutBody);
}

// Parses an authority such as host:port or [IPv6]:port. Unbracketed IPv6 uses the default port.
namespace PBOnlineEndpoint
{
	bool ParseHostPort(const FString& Authority, uint16 DefaultPort, FString& OutHost, uint16& OutPort);
}

// ---- r43: presence state machine (vanilla 12-16 session sequence, server log `[PARTY] Presence`) ----
// observed: InMatching=>InHall (first SetPresence) -> InHall=>InMatching -> (start/query ticket) ->
// InMatching=>InShowRoom -> InShowRoom=>InShootingRange -> InShootingRange=>InShowRoom ->
// InShowRoom=>InHall -> InHall=>InMatching -> ... (repeated re-matchmaking)
enum class EPBOnlinePresence : uint8
{
	InHall = 0,
	InMatching,
	InShowRoom,
	InShootingRange
};
const TCHAR* PBOnlinePresenceName(EPBOnlinePresence P);
bool PBOnlinePresenceFromName(const FString& Name, EPBOnlinePresence& OutPresence);
// allowed edges = the vanilla sequence + the natural reversals; self-transition allowed
// (vanilla log shows InMatching => InMatching re-asserts).
bool PBOnlinePresenceCanTransition(EPBOnlinePresence From, EPBOnlinePresence To);

// one online-chain step result (thread -> game thread snapshot + smoke assertions)
struct FPBOnlineChainReport
{
	FThreadSafeBool bHttpDiscoveryOK = false;
	FThreadSafeBool bHttpLoginOK = false;
	FThreadSafeBool bGateConnectOK = false;
	FThreadSafeBool bHandshakeEchoOK = false;
	FThreadSafeBool bMainMenuBatchOK = false;      // all 18 login-batch paths answered
	FThreadSafeBool bHeartbeatOK = false;          // at least one QueryPresence answered
	FThreadSafeBool bMatchmakingStartOK = false;
	FThreadSafeCounter HeartbeatCount;
	FThreadSafeCounter BatchAnswered;
};

// on-demand RPC queued to the gate worker (game thread -> worker thread; the worker's heartbeat loop
// drains it between QueryPresence beats). Used by the party/lobby/matchmaking port hooks.
struct FPBOnlinePendingRpc
{
	FString Route;
	TArray<uint8> Body;
	FThreadSafeBool bDone = false;
	int32 ErrorCode = -1;
	bool bReplied = false;
};

// the whole login chain as one worker thread (blocking sockets; the game thread is never stalled).
// Lifecycle: PBRecompOnline::StartChain spawns it; destructor / StopChain joins it.
class FPBOnlineGateWorker : public FRunnable
{
public:
	FPBOnlineGateWorker(const FString& InLogicServerURL, const FString& InPlayerId, float InHeartbeatSeconds);
	virtual ~FPBOnlineGateWorker() override;

	// FRunnable
	virtual bool Init() override { return true; }
	virtual uint32 Run() override;
	virtual void Stop() override;

	void RequestStop() { bStopRequested = true; }
	const FPBOnlineChainReport& GetReport() const { return Report; }
	bool IsFinished() const { return bFinished; }
	bool IsRunning() const { return bRunning; }
	TQueue<FPBOnlinePendingRpc*, EQueueMode::Spsc> PendingRpcs;

	FString Endpoint = TEXT("");    // gate "host:port" as returned by /connectServer (thread-written before alive)
	FString LastError = TEXT("");
	// ticket handoff from MessageId=-1 JSON pushes (CreateTicketServerCall / QueryTicketServerCall);
	// written only by the worker thread (RpcCall), read by the game thread after the chain stopped.
	FString LastTicketId;
	FString LastGameServerIP;
	// r43: presence state (game-thread writes via PBRecompOnline::SetPresence, worker reads for the
	// heartbeat check; worker syncs it from the QueryPresence response if the server disagrees).
	FString CurrentPresence = TEXT("InHall");
	// r43: auto-matchmaking demo driver (-PBAutoMatch): after the main-menu batch drive
	// InMatching -> Start -> Query -> ticket push -> (auto travel when -PBTravel is also given).
	bool bAutoMatchDemo = false;
	// persistent socket bytes: one Recv can deliver several frames (Start reply + 2 ticket pushes);
	// leftovers must survive between ReadFrame calls (local-buffer version dropped them).
	TArray<uint8> ReadBuf;
	// r43: raw Message body (field 4) of the last matched RPC reply; the heartbeat parses the
	// QueryPartyPresenceResponse presence out of it.
	TArray<uint8> LastReplyMessage;
	const FString& GetTicketId() const { return LastTicketId; }
	const FString& GetGameServerIP() const { return LastGameServerIP; }
	// parse a push frame: JSONResponseWrapper JSONMessage {ticketId, userIds, gameServerIP, ...}
	void NotePushFrame(const FString& PushPath, const FString& JsonMessage);

private:
	bool HttpDiscovery();
	bool HttpLogin();
	bool GateRun();
	bool SendFrameAll(FSocket* Socket, const TArray<uint8>& Frame);
	bool SocketSendAll(FSocket* Socket, const uint8* Data, int32 Size);
	// reads one framed packet (blocking until timeout); false = timeout/error/stop
	bool ReadFrame(FSocket* Socket, TArray<uint8>& OutFrame);
	// same as ReadFrame but gives up after MaxWaitSeconds (used to drain trailing push frames)
	bool TryReadFrame(FSocket* Socket, TArray<uint8>& OutFrame, double MaxWaitSeconds);
	// consume queued/soon-arriving frames after an RPC reply; MessageId=-1 JSON pushes feed NotePushFrame
	void DrainPushes(FSocket* Socket, double IdleSeconds);
	bool RpcCall(FSocket* Socket, int32 MessageId, const FString& Route, const TArray<uint8>* Body,
		int32& OutReplyId, int32& OutErrorCode, FString& OutReplyPath, double TimeoutSeconds);

	FString BaseHost;               // LogicServerURL without scheme
	uint16 BasePort = 8000;
	FString PlayerId;
	FString GateToken;              // JWT from /connectServer -> handshake route
	float HeartbeatSeconds = 15.0f;
	FThreadSafeBool bStopRequested;
	FThreadSafeBool bRunning;
	bool bFinished = false;
	FPBOnlineChainReport Report;
	int32 NextRpcId = 100;
};

// game-thread-facing lifecycle (single active worker; started by PB_GameInstance / smoke -online)
namespace PBRecompOnline
{
	bool StartChain(const FString& LogicServerURL, const FString& PlayerId, float HeartbeatSeconds = 15.0f);
	void StopChain();
	FPBOnlineGateWorker* GetWorker();
	FString GetLogicServerURL();    // -LogicServerURL from the command line ("" when absent)
	FString GetPlayerId();          // -PBPlayerId override, else the Goldberg/Steam id default
	// enqueue one RPC on the running gate socket; blocks the caller up to WaitTimeoutSeconds.
	// returns false when the chain is not alive or no reply came within the timeout.
	bool RequestRpc(const FString& Route, const TArray<uint8>& Body, int32& OutErrorCode, double WaitTimeoutSeconds = 8.0);
	bool RequestRpcEmpty(const FString& Route, int32& OutErrorCode, double WaitTimeoutSeconds = 8.0);
	// last matchmaking ticket state learned from the server's JSON pushes ("" until one arrived)
	FString GetMatchTicketId();
	FString GetGameServerIP();
	// ---- r43: presence state machine + travel-to-DS ----
	// validates the transition edge, sends /party.party/SetPresence and updates the worker state.
	bool SetPresence(const FString& NewPresence, int32& OutErrorCode);
	FString GetPresence();
	// request a ClientTravel to the game server (TRAVEL_Absolute). Address empty = use the last
	// gameServerIP from the ticket push. Executes on the game thread (AsyncTask -> PumpTravel).
	bool RequestTravel(const FString& Address = FString());
	bool IsTravelPending();
	void PumpTravel();                 // game-thread pump (no-op until a Game/PIE world + PC exists)
	void SetAutoTravel(bool bEnable);  // -PBTravel / API: travel as soon as gameServerIP arrives
	bool IsAutoTravelEnabled();
}

// smoke-visible trace counters (extern'd by PBRecompSmokeCommandlet.cpp)
extern int32 GPBOnlineHttpLoginCalls;
extern int32 GPBOnlineHandshakeOK;
extern int32 GPBOnlineHeartbeatsOK;
extern int32 GPBOnlineBatchAnswered;
extern int32 GPBOnlinePresenceTransitions;   // r43 accepted SetPresence transitions
extern int32 GPBOnlineTravelRequests;        // r43 RequestTravel accepted (queued on the game thread)
extern int32 GPBOnlineTravelExecuted;        // r43 ClientTravel actually issued (needs a live game world)
