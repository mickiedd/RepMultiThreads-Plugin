// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// Debug-string plumbing for the data/RPC push paths.
//
// Every debug string on those paths feeds development-only tooling: the per-record detail of the
// D_BandwidthData profile stream (Bandwidth Viewer), the per-player LOG_DEBUG_ENABLE_* traces, and
// the DumpAllObjs pending-RPC listing. None of it is needed by the wire protocol, so in Shipping
// the parameter is compiled out of the signature entirely and the argument is discarded textually
// at the call site - the caller-side expression (FString::Printf, GetObjName lookups, FString
// copies) is never emitted, so there is nothing to build, copy, or pass.
//
// Two positional flavours exist because C++ has no way to make a mid-signature parameter vanish
// without also removing one comma:
//   *_PARAM / TSREP_DEBUG_STR   - parameter sits mid-signature, ahead of defaulted arguments; the
//                                 macro carries the TRAILING comma.
//   *_PARAM_TAIL / *_STR_TAIL   - parameter is last; the macro carries the LEADING comma.
// Never write a comma of your own next to the tail flavour, or Shipping sees a dangling one.
//
// Usage:
//   void PushX(const void* Data, SIZE_T Size, TSREP_DEBUG_STR_PARAM int32 InPriority = 10);
//   PushX(Data, Size, TSREP_DEBUG_STR(FString::Printf(TEXT("%u"), MsgId)) HIGH_PRIORITY);
//
//   void PushY(const void* Data, SIZE_T Size TSREP_DEBUG_STR_PARAM_TAIL);
//   PushY(Data, Size TSREP_DEBUG_STR_TAIL(FString::Printf(TEXT("%u"), MsgId)));
//
// TSREP_DEBUG_STR_ARG is for the read side: logs that print a stored debug string as %s. This
// project sets bUseLoggingInShipping = true, so those UE_LOGs survive into Shipping even though the
// field they read does not; the macro substitutes a placeholder so the format string stays intact.
//
// The *_OUT_* flavours are for the archive write path (FTsRepArchive::Write / InnerWrite /
// WriteFullData / RequestNewlyAdded), which *produces* the trace rather than consuming one: the
// caller owns an FString and the callee appends to it, so the reference is non-const and the local
// itself must disappear in Shipping too. Declare the local with TSREP_DEBUG_STR_LOCAL and pass it
// with the ordinary TSREP_DEBUG_STR / TSREP_DEBUG_STR_TAIL argument macros:
//   void Write(FBitWriter& Writer TSREP_DEBUG_STR_OUT_PARAM_TAIL);
//   TSREP_DEBUG_STR_LOCAL(DebugStr);
//   Write(Writer TSREP_DEBUG_STR_TAIL(DebugStr));
// Anything else that touches the local (seeding it, logging it) must sit behind #if
// !UE_BUILD_SHIPPING, because in Shipping the variable does not exist at all.
#if UE_BUILD_SHIPPING
#define TSREP_DEBUG_STR_PARAM
#define TSREP_DEBUG_STR(...)
#define TSREP_DEBUG_STR_PARAM_TAIL
#define TSREP_DEBUG_STR_TAIL(...)
#define TSREP_DEBUG_STR_ARG(...) TEXT("<no-dbg>")
#define TSREP_DEBUG_STR_OUT_PARAM
#define TSREP_DEBUG_STR_OUT_PARAM_TAIL
#define TSREP_DEBUG_STR_LOCAL(...)
#else
#define TSREP_DEBUG_STR_PARAM const FString& InDebugStr,
#define TSREP_DEBUG_STR(...) __VA_ARGS__,
#define TSREP_DEBUG_STR_PARAM_TAIL , const FString& InDebugStr
#define TSREP_DEBUG_STR_TAIL(...) , __VA_ARGS__
#define TSREP_DEBUG_STR_ARG(...) *(__VA_ARGS__)
#define TSREP_DEBUG_STR_OUT_PARAM FString& OutDebugStr,
#define TSREP_DEBUG_STR_OUT_PARAM_TAIL , FString& OutDebugStr
#define TSREP_DEBUG_STR_LOCAL(Name) FString Name
#endif
