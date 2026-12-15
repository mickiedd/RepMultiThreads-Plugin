#pragma once

#include "CoreMinimal.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "HAL/ThreadSafeBool.h"
#include "Containers/Queue.h"
#include "Structs/ProfileStructs.h"

class FSocket;
class FRepStatsPlayerPingDeltaState;
struct FPendingStatsInput;

/**
* Built-in WebSocket server: browsers connect directly to UE without an external relay.
 *
* How it works:
*   UE listens on TCP -> completes the WebSocket handshake -> broadcasts JSON stats to connected browsers.
*   The browser opens the static index.html and receives data through ws://127.0.0.1:PORT.
 *
* Thread model:
*   Game-thread Ticker -> Broadcast*(): throttle, copy a raw snapshot, and enqueue FPendingStatsInput (SPSC).
*   Worker thread: accept connections, complete handshakes, dequeue raw data, serialize JSON, compress with
*   zlib, frame, and send.
*   Serialization and compression stay on the worker thread, keeping the game thread and measured stats clean.
 *
* Console variables:
*   tsrep.WsDebug.Enable  (int, default 0)    - master switch
*   tsrep.WsDebug.Port    (int, default 9876) - listen port
*   tsrep.WsDebug.Interval(float, default 1.0) - send interval in seconds
 */
class REPMULTITHREADS_API FRepStatsWsServer : public FRunnable
{
public:
	FRepStatsWsServer();
	virtual ~FRepStatsWsServer();

// --- FRunnable interface ---
	virtual bool Init() override;
	virtual uint32 Run() override;
	virtual void Stop() override;

/** Start the server and create its worker thread. Call on the game thread.
*  @param InListenPort  Listen port; <=0 uses tsrep.WsDebug.Port.
*  @param InThreadName  Worker-thread name, useful for separating server and client instances in a profiler.
	 */
	void Startup(int32 InListenPort = -1, const TCHAR* InThreadName = TEXT("RepStatsWsServer"));

/** Stop the server and its worker thread. Call on the game thread. */
	void Shutdown();

	/**
* Game-thread call: enqueue a stats snapshot for broadcast. The method throttles using tsrep.WsDebug.Interval.
	 */
	void BroadcastStats(const FTsRepNetProfileInfo& InStats);

	/**
* Game-thread call: send player Ping/position data independently of the per-frame stats stream.
	 * Uses bounded delta frames for routine changes and full snapshots for new dashboards/recovery.
	 */
	void BroadcastPlayerPings();

	/**
* Game-thread call: enqueue this frame's new bandwidth records for the Bandwidth Viewer tab.
* Consumes FTsRep::Cache().BandwidthRecords_GameThread directly and clears it afterward.
	 */
	void BroadcastBandwidthRecords();

	/**
* Game-thread call: enqueue this frame's client-side (receiver) bandwidth records for the Client RX tab.
* Consumes FTsRep::Cache().ClientBandwidthRecords_GameThread directly and clears it afterward.
* Call only from the client instance that listens on ClientPort.
	 */
	void BroadcastClientBandwidthRecords();

private:
/** State for one connected browser. */
	struct FClientState
	{
		FSocket* Socket           = nullptr;
		bool     bHandshakeDone   = false;
		bool     bFailed          = false;
		FString  RecvBuffer;               // 握手阶段的 HTTP 请求缓冲
		// Unsent bytes from previous Send calls. Non-blocking sockets can short-write under
		// kernel-buffer backpressure (Sent < requested with bOk=true); those bytes must be
		// retried on subsequent loop iterations rather than treated as a disconnect.
		TArray<uint8> SendBacklog;
	};

	/**
* String-dictionary compression reduces bandwidth. Object and parent names repeat often,
* so send each complete string once and send its index thereafter.
	 */
	struct FStringDictionary
	{
		// uint32 indices: a single bandwidth batch can hold up to MaxRecords (50000) records
		// with up to 3 independently-varying strings each, so the worst-case unique-string
		// count exceeds uint16 (65535). Keeping uint16 silently aliased later strings onto
		// earlier indices and corrupted decoding. The wire format emits these as decimal
		// JSON numbers, so widening costs nothing on the browser side.
		TMap<FString, uint32> StringToIndex;
		TArray<FString> IndexToString;

/** Return a string's dictionary index, adding it when needed. */
		uint32 GetOrAddIndex(const FString& Str)
		{
			if (uint32* ExistingIndex = StringToIndex.Find(Str))
			{
				return *ExistingIndex;
			}
			uint32 NewIndex = static_cast<uint32>(IndexToString.Num());
			IndexToString.Add(Str);
			StringToIndex.Add(Str, NewIndex);
			return NewIndex;
		}

/** Clear the dictionary; it is reset for each frame. */
		void Reset()
		{
			StringToIndex.Empty();
			IndexToString.Empty();
		}

/** Build dictionary JSON for the client decoder. */
		FString ToJSON() const
		{
			if (IndexToString.Num() == 0) return TEXT("[]");
			FString Result = TEXT("[");
			for (int32 i = 0; i < IndexToString.Num(); ++i)
			{
				if (i > 0) Result += TEXT(",");
				Result += TEXT("\"");
				Result += EscapeJsonString(IndexToString[i]);
				Result += TEXT("\"");
			}
			Result += TEXT("]");
			return Result;
		}

	private:
		// RFC 8259 §7 minimum string escape: \", \\, and the C0 control characters (0x00–0x1F).
		// `\b`, `\f`, `\n`, `\r`, `\t` use their named escapes; everything else in the control
		// range is emitted as `\uXXXX`. Non-ASCII characters above 0x1F are passed through —
		// the dashboard expects UTF-8, which we already emit.
		static FString EscapeJsonString(const FString& In)
		{
			FString Out;
			Out.Reserve(In.Len() + 8);
			for (TCHAR Ch : In)
			{
				switch (Ch)
				{
				case TEXT('\"'): Out += TEXT("\\\""); break;
				case TEXT('\\'): Out += TEXT("\\\\"); break;
				case TEXT('\b'): Out += TEXT("\\b"); break;
				case TEXT('\f'): Out += TEXT("\\f"); break;
				case TEXT('\n'): Out += TEXT("\\n"); break;
				case TEXT('\r'): Out += TEXT("\\r"); break;
				case TEXT('\t'): Out += TEXT("\\t"); break;
				default:
					if (static_cast<uint32>(Ch) < 0x20u)
					{
						Out += FString::Printf(TEXT("\\u%04x"), static_cast<uint32>(Ch));
					}
					else
					{
						Out.AppendChar(Ch);
					}
					break;
				}
			}
			return Out;
		}
	};

/** Try to complete the WebSocket HTTP upgrade handshake. Returns true on success. */
	bool TryHandshake(FClientState& Client);

/** Build a WebSocket text frame (server to client; no mask required). */
	static TArray<uint8> MakeWsTextFrame(const FString& Text);

/** Build a WebSocket binary frame (server to client; no mask required). */
	static TArray<uint8> MakeWsBinaryFrame(const TArray<uint8>& Payload);

/** Compress JSON into a browser-decodable binary payload (zlib plus a custom header). */
	static bool BuildCompressedPayload(const FString& JsonText, TArray<uint8>& OutPayload);

/** Extract Sec-WebSocket-Key from the HTTP request headers. */
	static FString ExtractWsKey(const FString& HttpRequest);

/** Calculate Sec-WebSocket-Accept from the client key. */
	static FString CalcWsAccept(const FString& ClientKey);

/** Serialize stats as JSON; PlayerPings are sent in a separate frame. */
	static FString SerializeStats(const FTsRepNetProfileInfo& Stats);

/** Serialize bandwidth records as JSON using dictionary-compressed strings. */
	FString SerializeBandwidthRecords(const TArray<FBandwidthProfileSingleData>& Records);

/** Serialize client receiver records as JSON (type: "client_bw_records") using dictionary-compressed strings. */
	FString SerializeClientBandwidthRecords(const TArray<FClientBandwidthRecord>& Records);

private:
	FRunnableThread*       Thread      = nullptr;
	FSocket*               ListenSocket = nullptr;
	TArray<FClientState>   Clients;

/** Listen port for this instance. Chosen at startup; <=0 falls back to tsrep.WsDebug.Port. Read by the worker. */
	int32 ListenPort = -1;

	FThreadSafeBool        bStopRequested;

/** Raw game-thread to worker queue (SPSC, lock-free). The worker serializes, compresses, frames, and sends. */
	TQueue<TUniquePtr<FPendingStatsInput>, EQueueMode::Spsc> PendingStatsInputs;

/** Last broadcast time, game-thread only. */
	double LastBroadcastTime = 0.0;

/** Last time player-Ping throttling allowed a send, game-thread only. */
	double LastPlayerPingsThrottleTime = 0.0;

	/** Last enqueued full player snapshot time, used for periodic recovery snapshots. */
	double LastPlayerPingsSnapshotTime = 0.0;

	/** Whether a player-state baseline has been sent. Game-thread only. */
	bool bPlayerPingsEverSent = false;
	bool bPlayerPingStreamResetPending = false;

	/** Incremented by the worker after each browser handshake to trigger a prompt recovery snapshot. */
	TAtomic<uint64> CompletedHandshakeGeneration{0};
	uint64 LastObservedHandshakeGeneration = 0;

	/** Player-state delta/coalescing state. Game-thread only. */
	TUniquePtr<FRepStatsPlayerPingDeltaState> PlayerPingDeltaState;

/** String dictionary for repeated object/property names. Worker-thread only because serialization runs there. */
	FStringDictionary StringDict;
};
