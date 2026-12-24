// bp-a r42 (round42): client online-stack implementation (see PBOnlineStack.h for the wire truth
// and the metaserver contract). The gate worker runs the exact byte sequence of
// metaserver/test/e2e-probe.js: HTTP GET / -> POST /connectServer -> TCP 6969 -> JWT-echo handshake
// -> main-menu RPC batch -> 15s QueryPresence heartbeat; matchmaking trio on demand.
#include "PBOnlineStack.h"
#include "PBSteamLoginId.h"

#include "Containers/Queue.h"
#include "HAL/RunnableThread.h"
#include "Json.h"
#include "Misc/CommandLine.h"
#include "Containers/StringConv.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonSerializer.h"
#include "Async/Async.h"
#include "Engine/Engine.h"
#include "Engine/LocalPlayer.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Sockets.h"
#include "SocketSubsystem.h"

DEFINE_LOG_CATEGORY_STATIC(LogPBOnline, Log, All);

int32 GPBOnlineHttpLoginCalls = 0;
int32 GPBOnlineHandshakeOK = 0;
int32 GPBOnlineHeartbeatsOK = 0;
int32 GPBOnlineBatchAnswered = 0;
int32 GPBOnlinePresenceTransitions = 0;
int32 GPBOnlineTravelRequests = 0;
int32 GPBOnlineTravelExecuted = 0;

namespace
{
	FSocket* PBOnlineConnectTcp(ISocketSubsystem* Sockets, const FString& Host, uint16 Port, const TCHAR* Description)
	{
		if (!Sockets || Host.IsEmpty() || Port == 0) return nullptr;

		const FAddressInfoResult AddressInfo = Sockets->GetAddressInfo(*Host, nullptr,
			EAddressInfoFlags::Default, NAME_None, ESocketType::SOCKTYPE_STREAM);
		for (const auto& Result : AddressInfo.Results)
		{
			TSharedRef<FInternetAddr> Address = Result.Address;
			Address->SetPort(Port);

			FSocket* Socket = Sockets->CreateSocket(NAME_Stream, Description, Address->GetProtocolType());
			if (!Socket) continue;
			Socket->SetNonBlocking(false);
			if (Socket->Connect(*Address)) return Socket;
			Sockets->DestroySocket(Socket);
		}
		return nullptr;
	}

	bool PBOnlineParsePort(const FString& Text, uint16& OutPort)
	{
		if (Text.IsEmpty()) return false;
		uint32 Value = 0;
		for (TCHAR Ch : Text)
		{
			if (Ch < TEXT('0') || Ch > TEXT('9')) return false;
			const uint32 Digit = (uint32)(Ch - TEXT('0'));
			if (Value > (MAX_uint16 - Digit) / 10) return false;
			Value = Value * 10 + Digit;
		}
		if (Value == 0) return false;
		OutPort = (uint16)Value;
		return true;
	}
}

namespace PBOnlineEndpoint
{
	bool ParseHostPort(const FString& Authority, uint16 DefaultPort, FString& OutHost, uint16& OutPort)
	{
		OutHost.Reset();
		OutPort = DefaultPort;
		const FString Value = Authority.TrimStartAndEnd();
		if (Value.IsEmpty() || DefaultPort == 0 || Value.Contains(TEXT("/")) || Value.Contains(TEXT(" ")))
		{
			return false;
		}

		if (Value.StartsWith(TEXT("[")))
		{
			int32 BracketEnd = INDEX_NONE;
			if (!Value.FindChar(']', BracketEnd) || BracketEnd <= 1) return false;
			OutHost = Value.Mid(1, BracketEnd - 1);
			const FString Suffix = Value.Mid(BracketEnd + 1);
			if (Suffix.IsEmpty()) return true;
			if (!Suffix.StartsWith(TEXT(":")) || !PBOnlineParsePort(Suffix.Mid(1), OutPort))
			{
				OutHost.Reset();
				OutPort = DefaultPort;
				return false;
			}
			return true;
		}

		int32 FirstColon = INDEX_NONE;
		int32 LastColon = INDEX_NONE;
		const bool bHasColon = Value.FindChar(':', FirstColon);
		const bool bHasLastColon = Value.FindLastChar(':', LastColon);
		if (!bHasColon)
		{
			OutHost = Value;
			return true;
		}
		if (!bHasLastColon || FirstColon != LastColon)
		{
			// Unbracketed IPv6 is accepted as a host using the default port only.
			OutHost = Value;
			return true;
		}

		OutHost = Value.Left(LastColon);
		if (OutHost.IsEmpty() || !PBOnlineParsePort(Value.Mid(LastColon + 1), OutPort))
		{
			OutHost.Reset();
			OutPort = DefaultPort;
			return false;
		}
		return true;
	}
}

// r43: presence state machine (names + allowed edges) --------------------------------------------
const TCHAR* PBOnlinePresenceName(EPBOnlinePresence P)
{
	switch (P)
	{
	case EPBOnlinePresence::InMatching: return TEXT("InMatching");
	case EPBOnlinePresence::InShowRoom: return TEXT("InShowRoom");
	case EPBOnlinePresence::InShootingRange: return TEXT("InShootingRange");
	case EPBOnlinePresence::InHall:
	default: return TEXT("InHall");
	}
}

bool PBOnlinePresenceFromName(const FString& Name, EPBOnlinePresence& OutPresence)
{
	if (Name == TEXT("InHall")) { OutPresence = EPBOnlinePresence::InHall; return true; }
	if (Name == TEXT("InMatching")) { OutPresence = EPBOnlinePresence::InMatching; return true; }
	if (Name == TEXT("InShowRoom")) { OutPresence = EPBOnlinePresence::InShowRoom; return true; }
	if (Name == TEXT("InShootingRange")) { OutPresence = EPBOnlinePresence::InShootingRange; return true; }
	return false;
}

bool PBOnlinePresenceCanTransition(EPBOnlinePresence From, EPBOnlinePresence To)
{
	if (From == To) return true;   // vanilla re-asserts (InMatching => InMatching)
	switch (From)
	{
	case EPBOnlinePresence::InHall:
		return To == EPBOnlinePresence::InMatching || To == EPBOnlinePresence::InShowRoom;
	case EPBOnlinePresence::InMatching:
		return To == EPBOnlinePresence::InHall || To == EPBOnlinePresence::InShowRoom;
	case EPBOnlinePresence::InShowRoom:
		return To == EPBOnlinePresence::InHall || To == EPBOnlinePresence::InShootingRange || To == EPBOnlinePresence::InMatching;
	case EPBOnlinePresence::InShootingRange:
		return To == EPBOnlinePresence::InShowRoom;
	default:
		return false;
	}
}

// =============================================================================================
// protobuf wire writer/reader (proto3: default-valued fields omitted, exactly like protobufjs)
// =============================================================================================
namespace PBOnlineProto
{
	void WriteVarint(TArray<uint8>& Out, uint64 Value)
	{
		while (true)
		{
			uint8 Byte = Value & 0x7F;
			Value >>= 7;
			Out.Add(Value ? uint8(Byte | 0x80) : Byte);
			if (!Value) break;
		}
	}

	void WriteTag(TArray<uint8>& Out, uint32 Field, uint8 WireType)
	{
		WriteVarint(Out, (uint64(Field) << 3) | WireType);
	}

	void WriteString(TArray<uint8>& Out, uint32 Field, const FString& Value)
	{
		FTCHARToUTF8 Utf8(*Value);
		const int32 Len = Utf8.Length();
		if (Len == 0) return;   // proto3: default (empty) omitted
		WriteTag(Out, Field, 2);
		WriteVarint(Out, (uint64)Len);
		Out.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Len);
	}

	void WriteBytesField(TArray<uint8>& Out, uint32 Field, const TArray<uint8>& Value)
	{
		if (Value.Num() == 0) return;
		WriteTag(Out, Field, 2);
		WriteVarint(Out, (uint64)Value.Num());
		Out.Append(Value);
	}

	TArray<uint8> EncodeRequest(int32 MessageId, const FString& RPCPath, const TArray<uint8>* Message)
	{
		TArray<uint8> Out;
		WriteTag(Out, 1, 0);
		WriteVarint(Out, (uint64)(uint32)MessageId);
		WriteString(Out, 2, RPCPath);
		// probe encodes Message even when empty (Buffer.alloc(0) -> field 3 present, length 0); mirror
		// that so the wire bytes equal the probe's frame() and handlers that read MessageBytes.length
		// never see undefined.
		WriteTag(Out, 3, 2);
		WriteVarint(Out, Message ? (uint64)Message->Num() : 0);
		if (Message && Message->Num())
		{
			Out.Append(*Message);
		}
		return Out;
	}

	bool ReadVarint(const uint8* Data, int32 Size, int32& At, uint64& OutValue)
	{
		uint64 Value = 0;
		int32 Shift = 0;
		while (At < Size)
		{
			uint8 Byte = Data[At++];
			Value |= (uint64)(Byte & 0x7F) << Shift;
			if (!(Byte & 0x80)) { OutValue = Value; return true; }
			Shift += 7;
			if (Shift > 63) return false;
		}
		return false;
	}

	bool DecodeResponse(const uint8* Data, int32 Size, int32& OutMessageId, FString& OutRPCPath, int32& OutErrorCode, FString* OutJsonMessage, TArray<uint8>* OutMessageBytes)
	{
		OutMessageId = 0;
		OutRPCPath.Reset();
		OutErrorCode = 0;
		if (OutJsonMessage) OutJsonMessage->Reset();
		if (OutMessageBytes) OutMessageBytes->Reset();
		int32 At = 0;
		while (At < Size)
		{
			uint64 Key = 0;
			if (!ReadVarint(Data, Size, At, Key)) return false;
			const uint64 Field = Key >> 3;
			const uint8 Wire = (uint8)(Key & 7);
			if (Wire == 0)
			{
				uint64 Value = 0;
				if (!ReadVarint(Data, Size, At, Value)) return false;
				if (Field == 1) OutMessageId = (int32)(uint32)Value;
				else if (Field == 3) OutErrorCode = (int32)(uint32)Value;
			}
			else if (Wire == 2)
			{
				uint64 Len = 0;
				if (!ReadVarint(Data, Size, At, Len)) return false;
				if (At + (int64)Len > Size) return false;
				if (Field == 2)
				{
					FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Data + At), (int32)Len);
					OutRPCPath = FString(Conv.Length(), Conv.Get());
				}
				else if (Field == 4 && (OutJsonMessage || OutMessageBytes))
				{
					// JSONResponseWrapper.JSONMessage (string, field 4) / ResponseWrapper.Message (bytes): same tag
					if (OutMessageBytes) OutMessageBytes->Append(Data + At, (int32)Len);
					if (OutJsonMessage)
					{
						FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Data + At), (int32)Len);
						*OutJsonMessage = FString(Conv.Length(), Conv.Get());
					}
				}
				At += (int32)Len;
			}
			else
			{
				return false;   // unsupported wire type in a response wrapper
			}
		}
		return true;
	}

	TArray<uint8> EncodeSetPartyPresence(const FString& Presence)
	{
		TArray<uint8> Out;
		WriteString(Out, 1, Presence);
		return Out;
	}

	TArray<uint8> EncodeQueryNotification(const FString& Platform, const FString& LanguageCode)
	{
		TArray<uint8> Out;
		WriteString(Out, 1, Platform);
		WriteString(Out, 2, LanguageCode);
		return Out;
	}

	TArray<uint8> EncodeStartMatchmaking(const FString& RequestorUserId, const FString& GameMode)
	{
		// StartMatchmakingRequest {1: MatchmakingPayload{1: MatchmakingRequestorUserId}, 2: string GameMode}
		// (Payload.MatchmakingRequestorUserId is REQUIRED server-side -- the audit's #1 crash fix)
		TArray<uint8> Out;
		TArray<uint8> Payload;
		WriteString(Payload, 1, RequestorUserId);
		if (Payload.Num())
		{
			WriteTag(Out, 1, 2);
			WriteVarint(Out, (uint64)Payload.Num());
			Out.Append(Payload);
		}
		WriteString(Out, 2, GameMode);
		return Out;
	}

	TArray<uint8> EncodeQueryUnityMatchmaking(const FString& UserId, const FString& TicketId)
	{
		// wire truth (server index.js QueryUnityMatchmaking handler): field1 = userId (steamid),
		// field2 = ticketId (uuid) -- the proto field NAMES are swapped in matchmaking_ext.proto.
		TArray<uint8> Out;
		WriteString(Out, 1, UserId);
		WriteString(Out, 2, TicketId);
		return Out;
	}

	TArray<uint8> EncodeStopUnityMatchmaking(const FString& UserId, const FString& TicketId)
	{
		// field1 = userId, field2 = ticketId (server stops by sreq.userId == field2 || field1)
		TArray<uint8> Out;
		WriteString(Out, 1, UserId);
		WriteString(Out, 2, TicketId);
		return Out;
	}
}

// =============================================================================================
// minimal blocking HTTP over ISocketSubsystem (the fixed Node/express server; JSON bodies)
// =============================================================================================
namespace PBOnlineHttp
{
	static bool SocketSendAll(FSocket* Socket, const uint8* Data, int32 Size)
	{
		int32 Sent = 0;
		while (Sent < Size)
		{
			int32 ThisSent = 0;
			if (!Socket->Send(Data + Sent, Size - Sent, ThisSent) || ThisSent <= 0)
			{
				return false;
			}
			Sent += ThisSent;
		}
		return true;
	}

	bool Request(const FString& Host, uint16 Port, const TCHAR* Verb, const TCHAR* PathAndQuery,
		const FString& Body, double TimeoutSeconds, FString& OutBody)
	{
		OutBody.Reset();
		ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		if (!Sockets) return false;

		// Resolve hostnames and try each returned address; never silently route a remote host to loopback.
		FSocket* Socket = PBOnlineConnectTcp(Sockets, Host, Port, TEXT("PBOnlineHttp"));
		if (!Socket)
		{
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline HTTP: cannot connect to %s:%u"), *Host, Port);
			return false;
		}
		auto CleanupSocket = [Sockets, &Socket]()
		{
			if (Socket) { Sockets->DestroySocket(Socket); Socket = nullptr; }
		};
		UE_LOG(LogPBOnline, Display, TEXT("PBOnline HTTP: %s %s connected host=%s port=%u"), Verb, PathAndQuery, *Host, Port);

		FTCHARToUTF8 BodyUtf8(*Body);
		FString Request = FString::Printf(
			TEXT("%s %s HTTP/1.1\r\nHost: %s:%u\r\nAccept: */*\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s"),
			Verb, PathAndQuery, *Host, Port, BodyUtf8.Length(), TEXT(""));
		// Body must be raw bytes, not the wide-string format above -> send head and body separately.
		FTCHARToUTF8 HeadUtf8(*Request.Left(Request.Find(TEXT("\r\n\r\n")) + 4));
		if (!SocketSendAll(Socket, reinterpret_cast<const uint8*>(HeadUtf8.Get()), HeadUtf8.Length()))
		{
			CleanupSocket();
			return false;
		}
		if (BodyUtf8.Length() > 0)
		{
			if (!SocketSendAll(Socket, reinterpret_cast<const uint8*>(BodyUtf8.Get()), BodyUtf8.Length()))
			{
				CleanupSocket();
				return false;
			}
		}

		// read until close (Connection: close keeps this simple and bounded)
		TArray<uint8> Raw;
		uint8 Chunk[4096];
		for (;;)
		{
			if (!Socket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(5.0)))
			{
				break;   // timeout with whatever we have
			}
			int32 Read = 0;
			if (!Socket->Recv(Chunk, sizeof(Chunk), Read) || Read == 0)
			{
				break;   // peer closed or error
			}
			Raw.Append(Chunk, Read);
			if (Raw.Num() > 1 << 20) break;   // 1MB sanity cap
		}

		// split headers/body on \r\n\r\n, expect "HTTP/1.1 200"
		UE_LOG(LogPBOnline, Display, TEXT("PBOnline HTTP: %s %s raw=%d"), Verb, PathAndQuery, Raw.Num());
		FString Head;
		int32 BodyStart = 0;
		FString RawText;
		{
			// headers are ASCII; find the separator in the raw bytes
			const ANSICHAR Sep[] = "\r\n\r\n";
			int32 Found = -1;
			for (int32 i = 0; i + 3 < Raw.Num(); ++i)
			{
				if (Raw[i] == 13 && Raw[i + 1] == 10 && Raw[i + 2] == 13 && Raw[i + 3] == 10) { Found = i; break; }
			}
			if (Found < 0) { UE_LOG(LogPBOnline, Warning, TEXT("PBOnline HTTP: no header terminator in %d raw bytes"), Raw.Num()); CleanupSocket(); return false; }
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline HTTP: first line = %s"), *Head.Left(60));
			{
				FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Raw.GetData()), Found);
				Head = FString(Conv.Length(), Conv.Get());
			}
			BodyStart = Found + 4;
		}
		if (!Head.StartsWith(TEXT("HTTP/1.1 200")) && !Head.StartsWith(TEXT("HTTP/1.0 200")))
		{
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline HTTP: %s %s -> %s"), Verb, PathAndQuery, *Head.Left(48));
			CleanupSocket();
			return false;
		}
		{
			FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Raw.GetData() + BodyStart), Raw.Num() - BodyStart);
			OutBody = FString(Conv.Length(), Conv.Get());
		}
		CleanupSocket();
		return true;
	}
}

// =============================================================================================
// lifecycle (game-thread facing)
// =============================================================================================
namespace
{
	FPBOnlineGateWorker* GPBOnlineWorker = nullptr;
	FRunnableThread* GPBOnlineThread = nullptr;
}

namespace PBRecompOnline
{
	FString GetLogicServerURL()
	{
		FString URL;
		FParse::Value(FCommandLine::Get(), TEXT("LogicServerURL="), URL);
		return URL;
	}

	FString GetPlayerId()
	{
		FString PlayerId;
		if (FParse::Value(FCommandLine::Get(), TEXT("PBPlayerId="), PlayerId) && PlayerId.Len())
		{
			return PlayerId;
		}
		// 12-16 vanilla capture: Goldberg/SteamID64 identity
		return TEXT("76561198222833676");
	}

	bool StartChain(const FString& LogicServerURL, const FString& PlayerId, float HeartbeatSeconds)
	{
		if (GPBOnlineThread)
		{
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: chain already running"));
			return false;
		}
		// r43: -PBTravel => auto travel to the DS as soon as the ticket push names the game server
		SetAutoTravel(FParse::Param(FCommandLine::Get(), TEXT("PBTravel")));
		FPBOnlineGateWorker* Worker = new FPBOnlineGateWorker(LogicServerURL, PlayerId, HeartbeatSeconds);
		GPBOnlineWorker = Worker;
		GPBOnlineThread = FRunnableThread::Create(Worker, TEXT("PBOnlineGate"), 0, TPri_Normal);
		if (!GPBOnlineThread)
		{
			delete Worker;
			GPBOnlineWorker = nullptr;
			return false;
		}
		UE_LOG(LogPBOnline, Display, TEXT("PBOnline: chain started (url=%s player=%s heartbeat=%.1fs)"), *LogicServerURL, *PlayerId, HeartbeatSeconds);
		return true;
	}

	void StopChain()
	{
		if (GPBOnlineWorker)
		{
			GPBOnlineWorker->RequestStop();
		}
		if (GPBOnlineThread)
		{
			GPBOnlineThread->WaitForCompletion();
			delete GPBOnlineThread;   // kills + joins the runnable
			GPBOnlineThread = nullptr;
		}
		GPBOnlineWorker = nullptr;
	}

	FPBOnlineGateWorker* GetWorker()
	{
		return GPBOnlineWorker;
	}

	bool RequestRpc(const FString& Route, const TArray<uint8>& Body, int32& OutErrorCode, double WaitTimeoutSeconds)
	{
		OutErrorCode = -1;
		FPBOnlineGateWorker* Worker = GPBOnlineWorker;
		if (!Worker || !Worker->IsRunning())
		{
			return false;
		}
		FPBOnlinePendingRpc* Pending = new FPBOnlinePendingRpc();
		Pending->Route = Route;
		Pending->Body = Body;
		Worker->PendingRpcs.Enqueue(Pending);
		const double Deadline = FPlatformTime::Seconds() + WaitTimeoutSeconds;
		while (!Pending->bDone && FPlatformTime::Seconds() < Deadline)
		{
			FPlatformProcess::Sleep(0.01f);
		}
		if (!Pending->bDone)
		{
			return false;   // worker will complete it later; struct intentionally leaked on this rare path
		}
		OutErrorCode = Pending->ErrorCode;
		const bool bReplied = Pending->bReplied;
		delete Pending;
		return bReplied;
	}

	bool RequestRpcEmpty(const FString& Route, int32& OutErrorCode, double WaitTimeoutSeconds)
	{
		TArray<uint8> Empty;
		return RequestRpc(Route, Empty, OutErrorCode, WaitTimeoutSeconds);
	}

	FString GetMatchTicketId()
	{
		FPBOnlineGateWorker* W = GPBOnlineWorker;
		return W ? W->GetTicketId() : FString();
	}

	FString GetGameServerIP()
	{
		FPBOnlineGateWorker* W = GPBOnlineWorker;
		return W ? W->GetGameServerIP() : FString();
	}

	// ---- r43: presence state machine ----
	bool SetPresence(const FString& NewPresence, int32& OutErrorCode)
	{
		OutErrorCode = -1;
		FPBOnlineGateWorker* W = GPBOnlineWorker;
		if (!W || !W->IsRunning())
		{
			OutErrorCode = -4;
			return false;
		}
		EPBOnlinePresence To;
		if (!PBOnlinePresenceFromName(NewPresence, To))
		{
			OutErrorCode = -3;
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: SetPresence unknown value '%s'"), *NewPresence);
			return false;
		}
		EPBOnlinePresence From = EPBOnlinePresence::InHall;
		PBOnlinePresenceFromName(W->CurrentPresence, From);
		if (!PBOnlinePresenceCanTransition(From, To))
		{
			// rejected edge: e.g. InHall -> InShootingRange (vanilla never jumps there; must pass through
			// InMatching/InShowRoom). No RPC is sent for a rejected edge.
			OutErrorCode = -2;
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: presence transition %s => %s REJECTED (not an allowed edge)"),
				*W->CurrentPresence, *NewPresence);
			return false;
		}
		const bool bOK = RequestRpc(TEXT("/party.party/SetPresence"), PBOnlineProto::EncodeSetPartyPresence(NewPresence), OutErrorCode, 8.0) && OutErrorCode == 0;
		if (bOK)
		{
			W->CurrentPresence = NewPresence;
			++GPBOnlinePresenceTransitions;
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline: presence %s => %s"), PBOnlinePresenceName(From), *NewPresence);
		}
		return bOK;
	}

	FString GetPresence()
	{
		FPBOnlineGateWorker* W = GPBOnlineWorker;
		return W ? W->CurrentPresence : FString();
	}
}

// r43: travel-to-DS state (game-thread pump). The gate worker calls RequestTravel when the ticket
// push carries gameServerIP (auto mode) or the game calls it manually; the actual ClientTravel runs
// on the game thread because the worker thread must not touch the engine world/PC.
namespace
{
	FCriticalSection GPBOnlineTravelLock;
	FString GPBOnlinePendingTravelAddress;
	bool GPBOnlineTravelPending = false;
	TAtomic<bool> GPBOnlineAutoTravel(false);
	FString GPBOnlineAutoTraveledTicket;   // one auto-travel per ticket (Query push repeats)
}

namespace PBRecompOnline
{
	void SetAutoTravel(bool bEnable)
	{
		GPBOnlineAutoTravel = bEnable;
	}

	bool IsAutoTravelEnabled()
	{
		return GPBOnlineAutoTravel;
	}

	bool RequestTravel(const FString& Address)
	{
		FString Target = Address;
		if (Target.IsEmpty())
		{
			FPBOnlineGateWorker* W = GPBOnlineWorker;
			if (W) Target = W->GetGameServerIP();
		}
		if (Target.IsEmpty())
		{
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: RequestTravel ignored (no gameServerIP / ticket yet)"));
			return false;
		}
		{
			FScopeLock Lock(&GPBOnlineTravelLock);
			GPBOnlinePendingTravelAddress = Target;
			GPBOnlineTravelPending = true;
		}
		++GPBOnlineTravelRequests;
		UE_LOG(LogPBOnline, Display, TEXT("PBOnline: travel requested -> %s (queued for the game thread; AsyncTask)"), *Target);
		AsyncTask(ENamedThreads::GameThread, []() { PBRecompOnline::PumpTravel(); });
		return true;
	}

	bool IsTravelPending()
	{
		FScopeLock Lock(&GPBOnlineTravelLock);
		return GPBOnlineTravelPending;
	}

	void PumpTravel()
	{
		// commandlet guard (same precedent as the SetBrush*/SetInputMode IsRunningCommandlet guards):
		// a smoke commandlet has no runnable game session -- travelling from it crashes the editor
		// (observed r43: exit 3 in UMG CreateWidgetInstance after a real ClientTravel attempt).
		// The request stays pending; a live -game run pumps it on the next RequestTravel/PumpTravel.
		if (IsRunningCommandlet())
		{
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline: travel deferred (commandlet -- no live game session)"));
			return;
		}
		FString Target;
		{
			FScopeLock Lock(&GPBOnlineTravelLock);
			if (!GPBOnlineTravelPending) return;
			Target = GPBOnlinePendingTravelAddress;
		}
		// only a real game/PIE world with a local player controller can travel; a commandlet has none
		APlayerController* PC = nullptr;
		if (GEngine)
		{
			for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
			{
				if (Ctx.WorldType == EWorldType::Game || Ctx.WorldType == EWorldType::PIE)
				{
					UWorld* World = Ctx.World();
					if (World)
					{
						PC = World->GetFirstPlayerController();
						if (PC) break;
					}
				}
			}
		}
		if (!PC)
		{
			// stays pending: the next RequestTravel/PumpTravel (once a game world exists) will retry
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: travel to %s deferred (no game world / player controller yet)"), *Target);
			return;
		}
		{
			FScopeLock Lock(&GPBOnlineTravelLock);
			GPBOnlineTravelPending = false;
		}
		++GPBOnlineTravelExecuted;
		// uniqid-v1: NMT_Login's UniqueId comes from ULocalPlayer::GetPreferredUniqueNetId()
		// (PendingNetGame.cpp NMT_Challenge handler). With the NULL OSS that is the hostname,
		// which the retail Steam DS rejects with "Illegal platform user". Override the cached id
		// with a Steam-shaped one (typeHash 3 + SteamID64) right before travelling.
		if (ULocalPlayer* LoginLocalPlayer = PC->GetLocalPlayer())
		{
			PBSteamLoginId::ApplyToLocalPlayer(LoginLocalPlayer, PBRecompOnline::GetPlayerId());
		}
		else
		{
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: no LocalPlayer on the travelling PlayerController; UniqueId override skipped"));
		}
		// uniqid-v1 (second half of the platform-user gate): the retail DS PreLogin token-checks
		// Options for "PlatformUniqueNetIDJsonString"; the retail client adds it through
		// ULocalPlayer::GetGameLoginOptions() as "<platform>:<uniqueid>". We append the same
		// option to the travel URL so it lands in NMT_Login's RequestURL via PartialURL.
		FString TravelTarget = Target;
		const FString PlatformJsonValue = PBSteamLoginId::GetPlatformUniqueNetIdJsonValue(PBRecompOnline::GetPlayerId());
		TravelTarget += Target.Contains(TEXT("?")) ? TEXT("&") : TEXT("?");
		TravelTarget += FString::Printf(TEXT("PlatformUniqueNetIDJsonString=%s"), *PlatformJsonValue);
		UE_LOG(LogPBOnline, Display, TEXT("PBOnline: TRAVEL -> %s (ClientTravel TRAVEL_Absolute, ticket=%s, PlatformUniqueNetIDJsonString=%s)"), *TravelTarget, *GetMatchTicketId(), *PlatformJsonValue);
		// UE client travel: "ip:port" address => connect to the DS; the server sends the map/mode URL
		// (the DS was spawned with -map=warehouse -mode=... by the metaserver room flow).
		PC->ClientTravel(TravelTarget, ETravelType::TRAVEL_Absolute);
	}
}

// =============================================================================================
// FPBOnlineGateWorker
// =============================================================================================
FPBOnlineGateWorker::FPBOnlineGateWorker(const FString& InLogicServerURL, const FString& InPlayerId, float InHeartbeatSeconds)
	: PlayerId(InPlayerId)
	, HeartbeatSeconds(InHeartbeatSeconds)
	, bStopRequested(false)
{
	bAutoMatchDemo = FParse::Param(FCommandLine::Get(), TEXT("PBAutoMatch"));
	// The socket HTTP client is plaintext; reject unsupported URL schemes instead of treating them as HTTP.
	FString Rest = InLogicServerURL;
	const int32 SchemeEnd = Rest.Find(TEXT("://"), ESearchCase::IgnoreCase);
	if (SchemeEnd != INDEX_NONE)
	{
		if (!Rest.Left(SchemeEnd).Equals(TEXT("http"), ESearchCase::IgnoreCase))
		{
			BasePort = 0;
			UE_LOG(LogPBOnline, Error, TEXT("PBOnline: unsupported LogicServerURL scheme in %s"), *InLogicServerURL);
			return;
		}
		Rest = Rest.Mid(SchemeEnd + 3);
	}
	int32 PathSlash = INDEX_NONE;
	Rest.FindChar('/', PathSlash);
	if (PathSlash != INDEX_NONE)
	{
		Rest = Rest.Left(PathSlash);
	}
	if (!PBOnlineEndpoint::ParseHostPort(Rest, 8000, BaseHost, BasePort))
	{
		BasePort = 0;
		UE_LOG(LogPBOnline, Error, TEXT("PBOnline: invalid LogicServerURL authority in %s"), *InLogicServerURL);
	}
}

FPBOnlineGateWorker::~FPBOnlineGateWorker()
{
	Stop();
}

void FPBOnlineGateWorker::Stop()
{
	bStopRequested = true;
}

uint32 FPBOnlineGateWorker::Run()
{
	bRunning = true;
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: login chain start (host=%s port=%u player=%s)"), *BaseHost, BasePort, *PlayerId);

	if (!HttpDiscovery())
	{
		LastError = TEXT("http discovery failed");
		UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: %s (continuing to /connectServer)"), *LastError);
	}
	if (!HttpLogin())
	{
		LastError = TEXT("http /connectServer failed");
		UE_LOG(LogPBOnline, Error, TEXT("PBOnline: %s -- login chain aborted"), *LastError);
		bRunning = false;
		bFinished = true;
		return 0;
	}
	GateRun();
	bRunning = false;
	bFinished = true;
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: login chain finished (heartbeats=%d batch=%d handshake=%d)"),
		Report.HeartbeatCount.GetValue(), Report.BatchAnswered.GetValue(), Report.bHandshakeEchoOK ? 1 : 0);
	return 0;
}

bool FPBOnlineGateWorker::HttpDiscovery()
{
	FString Body;
	if (!PBOnlineHttp::Request(BaseHost, BasePort, TEXT("GET"), TEXT("/"), FString(), 5.0, Body))
	{
		return false;
	}
	Report.bHttpDiscoveryOK = true;
	// servers[0].ipv4/port announce (matchmaking discovery)
	TSharedPtr<FJsonObject> Json;
	{
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Body);
		if (FJsonSerializer::Deserialize(Reader, Json) && Json.IsValid())
		{
			const TArray<TSharedPtr<FJsonValue>>* Servers = nullptr;
			if (Json->TryGetArrayField(TEXT("servers"), Servers) && Servers && Servers->Num())
			{
				const TSharedPtr<FJsonObject> S = (*Servers)[0]->AsObject();
				if (S)
				{
					UE_LOG(LogPBOnline, Display, TEXT("PBOnline: discovery ipv4=%s port=%u"),
						*S->GetStringField(TEXT("ipv4")), (uint32)S->GetNumberField(TEXT("port")));
				}
			}
		}
	}
	return true;
}

bool FPBOnlineGateWorker::HttpLogin()
{
	++GPBOnlineHttpLoginCalls;
	const FString Body = FString::Printf(TEXT("{\"playerId\":\"%s\",\"platform\":\"steam\",\"version\":\"124840\"}"), *PlayerId);
	FString Response;
	if (!PBOnlineHttp::Request(BaseHost, BasePort, TEXT("POST"), TEXT("/connectServer"), Body, 8.0, Response))
	{
		return false;
	}
	TSharedPtr<FJsonObject> Json;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Response);
	if (!FJsonSerializer::Deserialize(Reader, Json) || !Json.IsValid())
	{
		return false;
	}
	if ((int32)Json->GetNumberField(TEXT("error")) != 0)
	{
		UE_LOG(LogPBOnline, Error, TEXT("PBOnline: /connectServer error=%d"), (int32)Json->GetNumberField(TEXT("error")));
		return false;
	}
	GateToken = Json->GetStringField(TEXT("gateToken"));
	Endpoint = Json->GetStringField(TEXT("endpoint"));
	Report.bHttpLoginOK = true;
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: connectServer OK endpoint=%s token=%dB"), *Endpoint, GateToken.Len());
	return GateToken.Len() > 0 && Endpoint.Len() > 0;
}

bool FPBOnlineGateWorker::SocketSendAll(FSocket* Socket, const uint8* Data, int32 Size)
{
	int32 Sent = 0;
	while (Sent < Size)
	{
		int32 ThisSent = 0;
		if (!Socket->Send(Data + Sent, Size - Sent, ThisSent) || ThisSent <= 0)
		{
			return false;
		}
		Sent += ThisSent;
	}
	return true;
}

// gate wire frame = 4-byte big-endian length + RequestWrapper payload (probe.js frame()).
static TArray<uint8> PBFrameWithLength(const TArray<uint8>& Payload)
{
	TArray<uint8> Frame;
	Frame.Reserve(4 + Payload.Num());
	const uint32 Len = (uint32)Payload.Num();
	Frame.Add((uint8)(Len >> 24));
	Frame.Add((uint8)(Len >> 16));
	Frame.Add((uint8)(Len >> 8));
	Frame.Add((uint8)Len);
	Frame.Append(Payload);
	return Frame;
}

bool FPBOnlineGateWorker::SendFrameAll(FSocket* Socket, const TArray<uint8>& Payload)
{
	const TArray<uint8> Frame = PBFrameWithLength(Payload);
	return SocketSendAll(Socket, Frame.GetData(), Frame.Num());
}

bool FPBOnlineGateWorker::TryReadFrame(FSocket* Socket, TArray<uint8>& OutFrame, double MaxWaitSeconds)
{
	// The server writes several frames back-to-back (Start reply + binary ticket push + JSON ticket
	// push); one Recv can deliver them together. ReadBuf is a member so leftover bytes survive
	// between calls -- the earlier local-buffer version silently dropped them (lost ticketId).
	const double Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
	for (;;)
	{
		if (bStopRequested) return false;
		// peel one framed packet (4-byte BE length + payload) from the persistent buffer first
		while (ReadBuf.Num() >= 4)
		{
			const uint32 Len = (uint32(ReadBuf[0]) << 24) | (uint32(ReadBuf[1]) << 16) | (uint32(ReadBuf[2]) << 8) | uint32(ReadBuf[3]);
			if (Len > (1u << 22)) return false;   // 4MB sanity cap
			if ((uint32)ReadBuf.Num() < 4u + Len) break;
			OutFrame.SetNum(4 + (int32)Len, false);
			FMemory::Memcpy(OutFrame.GetData(), ReadBuf.GetData(), 4 + Len);
			ReadBuf.RemoveAt(0, 4 + Len);
			return true;
		}
		if (FPlatformTime::Seconds() >= Deadline) return false;
		if (Socket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromMilliseconds(50.0)))
		{
			uint8 Chunk[8192];
			int32 Read = 0;
			if (!Socket->Recv(Chunk, sizeof(Chunk), Read))
			{
				return false;   // connection closed/error
			}
			if (Read > 0)
			{
				ReadBuf.Append(Chunk, Read);
			}
		}
	}
}

bool FPBOnlineGateWorker::ReadFrame(FSocket* Socket, TArray<uint8>& OutFrame)
{
	return TryReadFrame(Socket, OutFrame, 30.0);
}

void FPBOnlineGateWorker::DrainPushes(FSocket* Socket, double IdleSeconds)
{
	// consume frames already queued (or arriving within IdleSeconds) after an RPC reply and route the
	// MessageId=-1 pushes to NotePushFrame -> ticketId / gameServerIP become available to the next RPC.
	TArray<uint8> Frame;
	while (TryReadFrame(Socket, Frame, IdleSeconds))
	{
		const uint8* Payload = Frame.GetData() + 4;
		const int32 PayloadSize = Frame.Num() - 4;
		int32 ReplyId = 0, ErrorCode = 0;
		FString ReplyPath, JsonMessage;
		if (!PBOnlineProto::DecodeResponse(Payload, PayloadSize, ReplyId, ReplyPath, ErrorCode, &JsonMessage))
		{
			break;
		}
		if (ReplyId == -1 || ReplyPath == TEXT("CreateTicketServerCall") || ReplyPath == TEXT("QueryTicketServerCall") || ReplyPath == TEXT("StartCreateTicketServerCall"))
		{
			NotePushFrame(ReplyPath, JsonMessage);
		}
		else
		{
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline: drain dropped frame id=%d path=%s (%dB)"), ReplyId, *ReplyPath, PayloadSize);
		}
	}
}

void FPBOnlineGateWorker::NotePushFrame(const FString& PushPath, const FString& JsonMessage)
{
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: push %s json=%s"), *PushPath, *JsonMessage.Left(240));
	if (JsonMessage.IsEmpty()) return;
	TSharedPtr<FJsonObject> Json;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(JsonMessage);
	if (!FJsonSerializer::Deserialize(Reader, Json) || !Json.IsValid()) return;
	FString TicketId;
	if (Json->TryGetStringField(TEXT("ticketId"), TicketId) && TicketId.Len())
	{
		LastTicketId = TicketId;
	}
	FString GameServerIP;
	if (Json->TryGetStringField(TEXT("gameServerIP"), GameServerIP) && GameServerIP.Len())
	{
		LastGameServerIP = GameServerIP;
		// r43: ticket found -> the ticket push names the DS. With -PBTravel (or SetAutoTravel) the
		// client initiates the travel right away (one auto-travel per ticket; Query pushes repeat).
		if (PBRecompOnline::IsAutoTravelEnabled() && LastTicketId != GPBOnlineAutoTraveledTicket)
		{
			GPBOnlineAutoTraveledTicket = LastTicketId;
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline: ticket found gameServerIP=%s -> auto travel (ticket=%s)"), *GameServerIP, *LastTicketId);
			PBRecompOnline::RequestTravel(GameServerIP);
		}
	}
}

bool FPBOnlineGateWorker::RpcCall(FSocket* Socket, int32 MessageId, const FString& Route, const TArray<uint8>* Body,
	int32& OutReplyId, int32& OutErrorCode, FString& OutReplyPath, double TimeoutSeconds)
{
	const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
	if (!SendFrameAll(Socket, PBOnlineProto::EncodeRequest(MessageId, Route, Body)))
	{
		return false;
	}
	for (;;)
	{
		if (FPlatformTime::Seconds() > Deadline) return false;
		TArray<uint8> Frame;
		if (!ReadFrame(Socket, Frame))
		{
			return false;
		}
		const uint8* Payload = Frame.GetData() + 4;
		const int32 PayloadSize = Frame.Num() - 4;
		int32 ReplyId = 0;
		FString ReplyPath;
		int32 ErrorCode = 0;
		FString JsonMessage;
		TArray<uint8> ReplyBytes;
		if (!PBOnlineProto::DecodeResponse(Payload, PayloadSize, ReplyId, ReplyPath, ErrorCode, &JsonMessage, &ReplyBytes))
		{
			return false;
		}
		if (ReplyId == MessageId)
		{
			LastReplyMessage = ReplyBytes;
			OutReplyId = ReplyId;
			OutErrorCode = ErrorCode;
			OutReplyPath = ReplyPath;
			return true;
		}
		// push frame with another MessageId (-1): ticket pushes carry the matchmaking ticketId
		// (CreateTicketServerCall / QueryTicketServerCall JSON) -> parse and remember.
		UE_LOG(LogPBOnline, Display, TEXT("PBOnline: push frame id=%d path=%s err=%d (%dB)"), ReplyId, *ReplyPath, ErrorCode, PayloadSize);
		NotePushFrame(ReplyPath, JsonMessage);
	}
}

// r43: QueryPartyPresenceResponse {1:int32 StatusCode; 2: repeated PartyMemberPresence{1:string UserId; 2:string Status}}
static bool PBParsePartyPresence(const TArray<uint8>& Body, FString& OutPresence)
{
	OutPresence.Reset();
	int32 At = 0;
	while (At < Body.Num())
	{
		uint64 Key = 0;
		if (!PBOnlineProto::ReadVarint(Body.GetData(), Body.Num(), At, Key)) return false;
		const uint64 Field = Key >> 3;
		const uint8 Wire = (uint8)(Key & 7);
		if (Wire == 0)
		{
			uint64 V = 0;
			if (!PBOnlineProto::ReadVarint(Body.GetData(), Body.Num(), At, V)) return false;
		}
		else if (Wire == 2)
		{
			uint64 Len = 0;
			if (!PBOnlineProto::ReadVarint(Body.GetData(), Body.Num(), At, Len)) return false;
			if (At + (int64)Len > Body.Num()) return false;
			if (Field == 2)
			{
				// nested PartyMemberPresence: find field 2 (Status string)
				int32 NAt = At;
				const int32 NEnd = At + (int32)Len;
				while (NAt < NEnd)
				{
					uint64 NKey = 0;
					if (!PBOnlineProto::ReadVarint(Body.GetData(), NEnd, NAt, NKey)) break;
					const uint64 NField = NKey >> 3;
					const uint8 NWire = (uint8)(NKey & 7);
					if (NWire == 0)
					{
						uint64 V = 0;
						if (!PBOnlineProto::ReadVarint(Body.GetData(), NEnd, NAt, V)) break;
					}
					else if (NWire == 2)
					{
						uint64 NLen = 0;
						if (!PBOnlineProto::ReadVarint(Body.GetData(), NEnd, NAt, NLen)) break;
						if (NAt + (int64)NLen > NEnd) break;
						if (NField == 2)
						{
							FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Body.GetData() + NAt), (int32)NLen);
							OutPresence = FString(Conv.Length(), Conv.Get());
						}
						NAt += (int32)NLen;
					}
					else break;
				}
			}
			At += (int32)Len;
		}
		else return false;
	}
	return OutPresence.Len() > 0;
}

bool FPBOnlineGateWorker::GateRun()
{
	ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!Sockets) return false;

	FString GateHost;
	uint16 GatePort = 0;
	if (!PBOnlineEndpoint::ParseHostPort(Endpoint, 6969, GateHost, GatePort))
	{
		UE_LOG(LogPBOnline, Error, TEXT("PBOnline: invalid gate endpoint %s"), *Endpoint);
		return false;
	}
	FSocket* Socket = PBOnlineConnectTcp(Sockets, GateHost, GatePort, TEXT("PBOnlineGate"));
	if (!Socket)
	{
		UE_LOG(LogPBOnline, Error, TEXT("PBOnline: gate connect %s:%u failed"), *GateHost, GatePort);
		return false;
	}
	auto CleanupSocket = [Sockets, &Socket]()
	{
		if (Socket) { Sockets->DestroySocket(Socket); Socket = nullptr; }
	};
	Report.bGateConnectOK = true;
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: gate connected %s:%u"), *GateHost, GatePort);

	// 1) handshake: frame(1, gateToken) -> server echoes the same bytes
	const TArray<uint8> HandshakePayload = PBOnlineProto::EncodeRequest(1, GateToken, nullptr);
	const TArray<uint8> Handshake = PBFrameWithLength(HandshakePayload);
	TArray<uint8> Echo;
	const bool bSentHs = SendFrameAll(Socket, HandshakePayload);
	const bool bReadHs = bSentHs && ReadFrame(Socket, Echo);
	if (!bSentHs || !bReadHs || Echo != Handshake)
	{
		FString HHex, EHex;
		for (int32 i = 0; i < FMath::Min(24, Handshake.Num()); ++i) HHex += FString::Printf(TEXT("%02x"), Handshake[i]);
		for (int32 i = 0; i < FMath::Min(24, Echo.Num()); ++i) EHex += FString::Printf(TEXT("%02x"), Echo[i]);
		UE_LOG(LogPBOnline, Error, TEXT("PBOnline: gate handshake echo mismatch sent=%d read=%d hlen=%d elen=%d h=%s e=%s"), bSentHs ? 1 : 0, bReadHs ? 1 : 0, Handshake.Num(), Echo.Num(), *HHex, *EHex);
		return false;
	}
	Report.bHandshakeEchoOK = true;
	++GPBOnlineHandshakeOK;
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: handshake OK (JWT %dB echoed)"), GateToken.Len());

	// 2) main-menu batch part 1 -- the 8 ack-only paths (probe ackPaths order)
	const TCHAR* AckPaths[] = {
		TEXT("/eventtracking.EventTracking/Record"),
		TEXT("/event.Event/QueryOperatingEvent"),
		TEXT("/mission.Mission/QueryProgress"),
		TEXT("/mission.Mission/QueryLoginRecord"),
		TEXT("/mission.Mission/QueryActivitiesInfo"),
		TEXT("/mission.Mission/QueryUserEvents"),
		TEXT("/chat.chat/TextFilter"),
		TEXT("/party.party/Get"),
	};
	NextRpcId = 100;
	int32 BatchFail = 0;
	for (const TCHAR* Route : AckPaths)
	{
		int32 ReplyId = 0, ErrorCode = 0;
		FString ReplyPath;
		if (RpcCall(Socket, NextRpcId++, Route, nullptr, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
		{
			Report.BatchAnswered.Increment();
		}
		else
		{
			++BatchFail;
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: batch no/err reply for %s"), Route);
		}
	}

	// 3) main-menu batch part 2 -- typed requests (probe group 3 order)
	struct FTypedCall { const TCHAR* Route; TArray<uint8> Body; };
	TArray<FTypedCall> Typed;
	{
		FTypedCall C; C.Route = TEXT("/profile.Profile/QueryCurrency"); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/notification.Notification/QueryNotification"); C.Body = PBOnlineProto::EncodeQueryNotification(TEXT("steam"), TEXT("en")); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/assets.Assets/QueryAssets"); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/assets.Assets/GetPlayerArchiveV2"); Typed.Add(MoveTemp(C));   // empty request body
		C.Route = TEXT("/assets.Assets/UpdateRoleArchiveV2"); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/assets.Assets/UpdateWeaponArchiveV2"); Typed.Add(MoveTemp(C)); // {PlayerId} optional; proto3 omitted-empty
		C.Route = TEXT("/playerdata.PlayerDataClient/GetDataStatisticsInfo"); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/party.party/Create"); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/party.party/SetPresence"); C.Body = PBOnlineProto::EncodeSetPartyPresence(TEXT("InHall")); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/party.party/QueryPresence"); Typed.Add(MoveTemp(C));
		C.Route = TEXT("/party.party/Ready"); Typed.Add(MoveTemp(C));
	}
	for (const FTypedCall& C : Typed)
	{
		int32 ReplyId = 0, ErrorCode = 0;
		FString ReplyPath;
		if (RpcCall(Socket, NextRpcId++, C.Route, C.Body.Num() ? &C.Body : nullptr, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
		{
			Report.BatchAnswered.Increment();
		}
		else
		{
			++BatchFail;
			UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: batch no/err reply for %s"), C.Route);
		}
	}
	Report.bMainMenuBatchOK = (BatchFail == 0);
	GPBOnlineBatchAnswered = Report.BatchAnswered.GetValue();
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: main-menu batch answered=%d fail=%d"), Report.BatchAnswered.GetValue(), BatchFail);

	// 4) matchmaking region/playlists (login-chain scope: query the pair, leave the trio for the flag)
	{
		int32 ReplyId = 0, ErrorCode = 0;
		FString ReplyPath;
		if (RpcCall(Socket, NextRpcId++, TEXT("/matchmaking.Matchmaking/QueryUnityMatchmakingRegion"), nullptr, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
		{
			Report.BatchAnswered.Increment();
		}
		if (RpcCall(Socket, NextRpcId++, TEXT("/matchmaking.Matchmaking/QueryPlayList"), nullptr, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
		{
			Report.BatchAnswered.Increment();
		}
	}

	// 4b) r43 -PBAutoMatch demo driver (opt-in test hook for a live -game run; the UI flow is not
	// wired): presence InMatching -> StartUnityMatchmaking(Rush_PVE_Normal) -> QueryUnityMatchmaking.
	// The ticket pushes carry ticketId/gameServerIP (DrainPushes -> NotePushFrame); -PBTravel then
	// triggers the DS travel through the game-thread pump.
	if (bAutoMatchDemo && !bStopRequested)
	{
		int32 ReplyId = 0, ErrorCode = 0;
		FString ReplyPath;
		TArray<uint8> PBody = PBOnlineProto::EncodeSetPartyPresence(TEXT("InMatching"));
		if (RpcCall(Socket, NextRpcId++, TEXT("/party.party/SetPresence"), &PBody, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
		{
			CurrentPresence = TEXT("InMatching");
			++GPBOnlinePresenceTransitions;
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline: presence InHall => InMatching (auto-match driver)"));
		}
		const TArray<uint8> SBody = PBOnlineProto::EncodeStartMatchmaking(PlayerId, TEXT("Rush_PVE_Normal"));
		if (RpcCall(Socket, NextRpcId++, TEXT("/matchmaking.Matchmaking/StartUnityMatchmaking"), &SBody, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
		{
			DrainPushes(Socket, 0.25);   // CreateTicketServerCall -> LastTicketId
			const TArray<uint8> QBody = PBOnlineProto::EncodeQueryUnityMatchmaking(PlayerId, LastTicketId);
			if (RpcCall(Socket, NextRpcId++, TEXT("/matchmaking.Matchmaking/QueryUnityMatchmaking"), &QBody, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
			{
				DrainPushes(Socket, 0.35);   // QueryTicketServerCall -> gameServerIP (+ auto travel)
			}
			UE_LOG(LogPBOnline, Display, TEXT("PBOnline: auto-match driver done ticket=%s ds=%s"), *LastTicketId, *LastGameServerIP);
		}
	}

	// 5) heartbeat loop: 15s QueryPresence (vanilla cadence) until stopped
	const float Interval = FMath::Max(0.5f, HeartbeatSeconds);
	double NextBeat = FPlatformTime::Seconds() + Interval;
	while (!bStopRequested)
	{
		FPlatformProcess::Sleep(0.2f);
		if (bStopRequested) break;
		const double Now = FPlatformTime::Seconds();
		// drain on-demand RPCs queued by the game thread (party / lobby / matchmaking hooks)
		{
			FPBOnlinePendingRpc* Pending = nullptr;
			while (PendingRpcs.Dequeue(Pending))
			{
				if (!Pending) continue;
				int32 ReplyId = 0, ErrorCode = -1;
				FString ReplyPath;
				const bool bReplied = RpcCall(Socket, NextRpcId++, Pending->Route,
					Pending->Body.Num() ? &Pending->Body : nullptr, ReplyId, ErrorCode, ReplyPath, 6.0);
				// trailing pushes (Start's CreateTicketServerCall ticketId etc.) must be consumed before
				// the game thread continues to the next RPC in the trio (Query/Stop need the ticketId).
				if (bReplied) DrainPushes(Socket, 0.15);
				Pending->bReplied = bReplied;
				Pending->ErrorCode = ErrorCode;
				Pending->bDone = true;
				UE_LOG(LogPBOnline, Display, TEXT("PBOnline: queued RPC %s -> replied=%d err=%d"), *Pending->Route, bReplied ? 1 : 0, ErrorCode);
			}
		}
		if (Now >= NextBeat)
		{
			NextBeat = Now + Interval;
			int32 ReplyId = 0, ErrorCode = 0;
			FString ReplyPath;
			if (RpcCall(Socket, NextRpcId++, TEXT("/party.party/QueryPresence"), nullptr, ReplyId, ErrorCode, ReplyPath, 6.0) && ErrorCode == 0)
			{
				Report.HeartbeatCount.Increment();
				Report.bHeartbeatOK = true;
				++GPBOnlineHeartbeatsOK;
				// r43: the heartbeat reply carries the server-side presence (PartyMembers[0].Status):
				// log it and treat the server as authoritative when it disagrees with our local state.
				FString ServerPresence;
				const bool bParsed = PBParsePartyPresence(LastReplyMessage, ServerPresence);
				if (bParsed && ServerPresence != CurrentPresence)
				{
					UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: heartbeat presence server=%s differs from local=%s -> syncing"), *ServerPresence, *CurrentPresence);
					CurrentPresence = ServerPresence;
				}
				UE_LOG(LogPBOnline, Display, TEXT("PBOnline: heartbeat QueryPresence OK (#%d) presence=%s"), Report.HeartbeatCount.GetValue(), bParsed ? *ServerPresence : TEXT("?"));
			}
			else
			{
				UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: heartbeat QueryPresence failed -- gate lost, leaving the chain"));
				break;
			}
		}
	}
	Socket->Close();
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: gate closed (heartbeats=%d)"), Report.HeartbeatCount.GetValue());
	return true;
}

// =============================================================================================
// shell class method bodies (declarations: PBGenerated.h bp-a r42 blocks; see PBOnlineStack.h)
// =============================================================================================
#include "PBGenerated.h"

static int32 GPBOnlineLastMatchmakingError = 0;

// ---- UPBOnlineSessionClient (UOnlineSessionClient): chain lifecycle ----
void UPBOnlineSessionClient::PBOnlineStartChain(const FString& LogicServerURL)
{
	PBRecompOnline::StartChain(LogicServerURL, PBRecompOnline::GetPlayerId(), 15.0f);
}

void UPBOnlineSessionClient::PBOnlineStopChain()
{
	PBRecompOnline::StopChain();
}

bool UPBOnlineSessionClient::PBOnlineIsChainAlive() const
{
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	return W && W->IsRunning();
}

bool UPBOnlineSessionClient::PBOnlineHandshakeSucceeded() const
{
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	return W && W->GetReport().bHandshakeEchoOK;
}

FString UPBOnlineSessionClient::PBOnlineResolveLogicServerURL()
{
	return PBRecompOnline::GetLogicServerURL();
}

// ---- UPBAuthManager (ULocalPlayerSubsystem): login / account flow driver ----
bool UPBAuthManager::PBOnlineLogin()
{
	const FString URL = PBRecompOnline::GetLogicServerURL();
	if (URL.IsEmpty())
	{
		UE_LOG(LogPBOnline, Warning, TEXT("PBOnline: PBOnlineLogin without -LogicServerURL (silent no-op)"));
		return false;
	}
	bPBLoggedIn = PBRecompOnline::StartChain(URL, PBRecompOnline::GetPlayerId(), 15.0f);
	return bPBLoggedIn;
}

void UPBAuthManager::PBOnlineLogout()
{
	PBRecompOnline::StopChain();
	bPBLoggedIn = false;
}

FString UPBAuthManager::PBOnlineServerURL() const
{
	return PBRecompOnline::GetLogicServerURL();
}

// ---- UPBPartyManager (UGameInstanceSubsystem): party RPC hooks ----
bool UPBPartyManager::PBOnlinePartyCreate()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/party.party/Create"), E) && E == 0;
}

bool UPBPartyManager::PBOnlinePartyGet()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/party.party/Get"), E) && E == 0;
}

bool UPBPartyManager::PBOnlineSetPresence(const FString& Presence)
{
	// r43: presence state machine (validates the edge, sends SetPresence, updates the local state).
	// Allowed vanilla sequence: InHall->InMatching->InShowRoom->InShootingRange->InShowRoom->InHall...
	int32 E = -1;
	return PBRecompOnline::SetPresence(Presence, E);
}

bool UPBPartyManager::PBOnlineQueryPresence()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/party.party/QueryPresence"), E) && E == 0;
}

bool UPBPartyManager::PBOnlinePartyReady()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/party.party/Ready"), E) && E == 0;
}

// ---- UPBLobbyManager (UGameInstanceSubsystem): hall RPC hooks ----
bool UPBLobbyManager::PBOnlineEnterHall()
{
	// r43: state-machine edge (InShowRoom/InMatching -> InHall) + QueryPresence confirm
	int32 E = -1;
	if (!PBRecompOnline::SetPresence(TEXT("InHall"), E))
	{
		return false;
	}
	return PBRecompOnline::RequestRpcEmpty(TEXT("/party.party/QueryPresence"), E) && E == 0;
}

bool UPBLobbyManager::PBOnlineEnterShowRoom()
{
	// r43: main menu -> showroom (weapon customization). Vanilla: InMatching=>InShowRoom.
	int32 E = -1;
	return PBRecompOnline::SetPresence(TEXT("InShowRoom"), E);
}

bool UPBLobbyManager::PBOnlineEnterShootingRange()
{
	// r43: showroom -> shooting range (InShowRoom=>InShootingRange)
	int32 E = -1;
	return PBRecompOnline::SetPresence(TEXT("InShootingRange"), E);
}

bool UPBLobbyManager::PBOnlineLeaveShootingRange()
{
	// r43: shooting range -> showroom (InShootingRange=>InShowRoom)
	int32 E = -1;
	return PBRecompOnline::SetPresence(TEXT("InShowRoom"), E);
}

bool UPBLobbyManager::PBOnlineTravelToGameServer()
{
	// r43: travel-to-DS using the ticket's gameServerIP (ClientTravel on the game thread)
	return PBRecompOnline::RequestTravel();
}

bool UPBLobbyManager::PBOnlineQueryNotifications()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpc(TEXT("/notification.Notification/QueryNotification"),
		PBOnlineProto::EncodeQueryNotification(TEXT("steam"), TEXT("en")), E) && E == 0;
}

bool UPBLobbyManager::PBOnlineQueryAssets()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/assets.Assets/QueryAssets"), E) && E == 0;
}

bool UPBLobbyManager::PBOnlineGetPlayerArchive()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/assets.Assets/GetPlayerArchiveV2"), E) && E == 0;
}

bool UPBLobbyManager::PBOnlineQueryCurrency()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/profile.Profile/QueryCurrency"), E) && E == 0;
}

bool UPBLobbyManager::PBOnlineIsInHall() const
{
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	return W && W->GetReport().bHandshakeEchoOK && W->GetReport().bMainMenuBatchOK;
}

// ---- UPBMatchmakingManager (UGameInstanceSubsystem): matchmaking trio ----
bool UPBMatchmakingManager::PBOnlineStartMatchmaking(const FString& GameMode)
{
	// StartUnityMatchmaking always carries Payload.MatchmakingRequestorUserId (hard requirement:
	// audit 5.3 + server crash fix 779efab -- omitted Payload used to kill the whole gate socket).
	const TArray<uint8> Body = PBOnlineProto::EncodeStartMatchmaking(PBRecompOnline::GetPlayerId(), GameMode);
	int32 E = -1;
	const bool bOK = PBRecompOnline::RequestRpc(TEXT("/matchmaking.Matchmaking/StartUnityMatchmaking"), Body, E) && E == 0;
	GPBOnlineLastMatchmakingError = E;
	return bOK;
}

bool UPBMatchmakingManager::PBOnlineQueryMatchmaking()
{
	// QueryUnityMatchmakingReq: field1 = userId, field2 = ticketId (wire semantics; see encoder).
	// Server looks the ticket up by ticketId first, then falls back to a userId scan -> both carried.
	int32 E = -1;
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	const FString TicketId = W ? W->GetTicketId() : FString();
	const TArray<uint8> Body = PBOnlineProto::EncodeQueryUnityMatchmaking(PBRecompOnline::GetPlayerId(), TicketId);
	const bool bOK = PBRecompOnline::RequestRpc(TEXT("/matchmaking.Matchmaking/QueryUnityMatchmaking"), Body, E) && E == 0;
	GPBOnlineLastMatchmakingError = E;
	return bOK;
}

bool UPBMatchmakingManager::PBOnlineStopMatchmaking()
{
	// StopUnityMatchmakingReq: field1 = userId, field2 = ticketId (server stops by field2 first)
	int32 E = -1;
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	const FString TicketId = W ? W->GetTicketId() : FString();
	const TArray<uint8> Body = PBOnlineProto::EncodeStopUnityMatchmaking(PBRecompOnline::GetPlayerId(), TicketId);
	const bool bOK = PBRecompOnline::RequestRpc(TEXT("/matchmaking.Matchmaking/StopUnityMatchmaking"), Body, E) && E == 0;
	GPBOnlineLastMatchmakingError = E;
	return bOK;
}

FString UPBMatchmakingManager::PBOnlineGetTicketId() const
{
	return PBRecompOnline::GetMatchTicketId();
}

FString UPBMatchmakingManager::PBOnlineGetGameServerIP() const
{
	return PBRecompOnline::GetGameServerIP();
}

bool UPBMatchmakingManager::PBOnlineQueryMatchmakingRegion()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/matchmaking.Matchmaking/QueryUnityMatchmakingRegion"), E) && E == 0;
}

bool UPBMatchmakingManager::PBOnlineQueryPlayList()
{
	int32 E = -1;
	return PBRecompOnline::RequestRpcEmpty(TEXT("/matchmaking.Matchmaking/QueryPlayList"), E) && E == 0;
}

int32 UPBMatchmakingManager::PBOnlineLastMatchmakingError() const
{
	return GPBOnlineLastMatchmakingError;
}

// ---- UPBLogicServerLibrary (UBlueprintFunctionLibrary): -LogicServerURL + chain status ----
FString UPBLogicServerLibrary::PBOnlineGetLogicServerURL()
{
	return PBRecompOnline::GetLogicServerURL();
}

FString UPBLogicServerLibrary::PBOnlineGetPlayerId()
{
	return PBRecompOnline::GetPlayerId();
}

bool UPBLogicServerLibrary::PBOnlineIsChainConnected()
{
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	return W && W->GetReport().bHandshakeEchoOK;
}

FString UPBLogicServerLibrary::PBOnlineGetGateEndpoint()
{
	FPBOnlineGateWorker* W = PBRecompOnline::GetWorker();
	return W ? W->Endpoint : FString();
}

bool UPBLogicServerLibrary::PBOnlineBeginLogin()
{
	const FString URL = PBRecompOnline::GetLogicServerURL();
	if (URL.IsEmpty()) return false;
	return PBRecompOnline::StartChain(URL, PBRecompOnline::GetPlayerId(), 15.0f);
}

void UPBLogicServerLibrary::PBOnlineEndLogin()
{
	PBRecompOnline::StopChain();
}

// ---- APBGameSession (AGameSession): RegisterServer (original FUN_167de00 was not ported) ----
void APBGameSession::RegisterServer()
{
	// Port boundary (documented): the DS->metaserver registration loop is the P4 "专服→逻辑服上报闭环"
	// (gap_audit 1.4); the client->metaserver login chain is what the e2e acceptance exercises here.
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: APBGameSession::RegisterServer (log-only boundary; DS registration is P4)"));
}

void APBGameSession::UnregisterServer()
{
	UE_LOG(LogPBOnline, Display, TEXT("PBOnline: APBGameSession::UnregisterServer (log-only boundary)"));
}


// ---- r43: presence / travel shell entry points (declarations in PBGenerated.h) ----
bool UPBOnlineSessionClient::PBOnlineTravelToGameServer()
{
	return PBRecompOnline::RequestTravel();
}

bool UPBMatchmakingManager::PBOnlineTravelToGameServer()
{
	return PBRecompOnline::RequestTravel();
}

FString UPBLogicServerLibrary::PBOnlineGetPresence()
{
	return PBRecompOnline::GetPresence();
}
