// Fixture for MonolithExternalToolsTest.cpp. UHT cannot place a UCLASS behind WITH_DEV_AUTOMATION_TESTS, so it
// always compiles; only the tests register it.
#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "MonolithExternalToolsTestFixture.generated.h"

/**
 * Fixture tools for the external-tools
 * automation tests.
 */
UCLASS()
class UMonolithExternalToolsTestFixture : public UObject
{
	GENERATED_BODY()

public:
	/**
	 * Echoes a query back
	 * on two lines.
	 * @param Query Text to echo.
	 * @param MaxResults Cap on the
	 * result count.
	 * @return JSON object { query, max }.
	 */
	UFUNCTION(Category = "Fixture|Echo")
	static FString EchoQuery(const FString& Query, const int32 MaxResults = 10);

	UFUNCTION(meta = (MonolithAction = "sum"))
	static int32 AddNumbers(int32 A, int32 B);

	UFUNCTION(meta = (MonolithAction = "Not A Name"))
	static int32 BadOverride();

	/** Returns the text it received, untouched. */
	UFUNCTION()
	static FString ReturnText(const FString& Text);

	UFUNCTION()
	static FString DescribeClass(UClass* Class);

	UFUNCTION()
	static UClass* GetFixtureClass();

	UFUNCTION()
	static void SplitFlag(const FString& Name, bool bUpperCase, FString& OutName, bool& bWasEmpty);

	UFUNCTION()
	static FString AlwaysFails();

	/** Not static, so never a tool. */
	UFUNCTION()
	void NotATool();
};
