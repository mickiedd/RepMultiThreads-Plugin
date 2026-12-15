// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "TsRepClientWire.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterPortBootstrapTest,
    "RepMultiThreads.WireCompat.LocalDS.RouterPortBootstrap",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepRouterPortBootstrapTest::RunTest(const FString& Parameters)
{
    for (uint16 Port : { uint16(9527), uint16(19527), uint16(59527) })
    {
        FTsRepWriter Writer;
        TestTrue(TEXT("实际 bootstrap 序列化成功"), TsRepClientWire::WriteBootstrap(Writer, 42, FGuid(1, 2, 3, 4), Port));
        TsRepWireCompat::FEndpointBootstrapFrame Frame;
        TestTrue(TEXT("新客户端解析默认和非默认路由端口"), TsRepWireCompat::ParseEndpointBootstrapFrame(
            Writer.GetBuffer(), Writer.GetDataSize(), Frame) == TsRepWireCompat::EEndpointBootstrapFrameResult::Valid);
        TestEqual(TEXT("路由端口往返一致"), Frame.RouterPort, Port);
        TestEqual(TEXT("默认端口保留旧版帧长度"), Writer.GetDataSize(), Port == 9527 ?
            TsRepWireCompat::EndpointBootstrapFrameBytes : TsRepWireCompat::EndpointBootstrapRouterPortFrameBytes);
        TestEqual(TEXT("默认端口保留旧版帧版本"), Frame.FrameVersion, Port == 9527 ?
            TsRepWireCompat::EndpointBootstrapVersion : TsRepWireCompat::EndpointBootstrapRouterPortVersion);
        TestTrue(TEXT("截断帧不能接受"), TsRepWireCompat::ParseEndpointBootstrapFrame(
            Writer.GetBuffer(), Writer.GetDataSize() - 1, Frame) == TsRepWireCompat::EEndpointBootstrapFrameResult::Malformed);
    }
    FTsRepWriter Invalid;
    TestFalse(TEXT("零端口不能编码"), TsRepClientWire::WriteBootstrap(Invalid, 42, FGuid(1, 2, 3, 4), 0));
    FTsRepWriter MissingFeature;
    MissingFeature << TsRepWireCompat::EndpointBootstrapMagic << TsRepWireCompat::EndpointBootstrapRouterPortVersion;
    MissingFeature << uint64(42) << FGuid(1, 2, 3, 4) << TsRepWireCompat::TsRepProtocolVersion;
    MissingFeature << TsRepWireCompat::TsRepAdvertisedFeatureBits << uint16(19527);
    TsRepWireCompat::FEndpointBootstrapFrame Frame;
    TestTrue(TEXT("新版帧缺少能力位则拒绝"), TsRepWireCompat::ParseEndpointBootstrapFrame(
        MissingFeature.GetBuffer(), MissingFeature.GetDataSize(), Frame) == TsRepWireCompat::EEndpointBootstrapFrameResult::Malformed);
    return true;
}

#endif
