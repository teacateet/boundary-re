#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "PBOnlineStack.h"
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPBOnlineEndpointParseTest, "ProjectBoundary.OnlineEndpoint.ParseHostPort",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::CommandletContext | EAutomationTestFlags::EngineFilter)

bool FPBOnlineEndpointParseTest::RunTest(const FString& Parameters)
{
	FString Host;
	uint16 Port = 0;
	auto ExpectValid = [this, &Host, &Port](const TCHAR* Input, uint16 DefaultPort, const TCHAR* ExpectedHost, uint16 ExpectedPort)
	{
		TestTrue(FString::Printf(TEXT("parse %s"), Input), PBOnlineEndpoint::ParseHostPort(Input, DefaultPort, Host, Port));
		TestEqual(TEXT("parsed host"), Host, FString(ExpectedHost));
		TestEqual(TEXT("parsed port"), (int32)Port, (int32)ExpectedPort);
	};
	auto ExpectInvalid = [this, &Host, &Port](const TCHAR* Input)
	{
		TestFalse(FString::Printf(TEXT("reject %s"), Input), PBOnlineEndpoint::ParseHostPort(Input, 8000, Host, Port));
		TestTrue(TEXT("invalid parse clears host"), Host.IsEmpty());
	};

	ExpectValid(TEXT("127.0.0.1"), 8000, TEXT("127.0.0.1"), 8000);
	ExpectValid(TEXT("logic.example.test:8123"), 8000, TEXT("logic.example.test"), 8123);
	ExpectValid(TEXT("[2001:db8::1]:6969"), 8000, TEXT("2001:db8::1"), 6969);
	ExpectValid(TEXT("[::1]"), 8000, TEXT("::1"), 8000);
	ExpectValid(TEXT("2001:db8::1"), 8000, TEXT("2001:db8::1"), 8000);
	ExpectInvalid(TEXT("logic.example.test:0"));
	ExpectInvalid(TEXT("logic.example.test:65536"));
	ExpectInvalid(TEXT("logic.example.test:abc"));
	ExpectInvalid(TEXT("[::1]:6969/path"));
	ExpectInvalid(TEXT(""));
	return !HasAnyErrors();
}

#endif
