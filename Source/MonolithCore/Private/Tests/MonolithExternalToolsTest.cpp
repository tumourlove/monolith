// SPDX-License-Identifier: MIT
// Automation tests for UMonolithExternalTools, the link-free door into FMonolithToolRegistry.
//
// Goals:
//   - RegisterToolClass exposes every static UFUNCTION of a class, and only those, as snake_case actions.
//   - The param schema carries types, @param descriptions, C++ defaults and the C++ name as an alias.
//   - Calls convert JSON params, apply C++ defaults, and return a JSON-object string as the result itself.
//   - A string param accepts a JSON object; an object param resolves a path and rejects a bad one.
//   - An object param accepts a bare package path for an asset, as the rest of Monolith does.
//   - Output params come back by name; a raised script error fails the action with its message.
//   - The class comment becomes the namespace description; MonolithAction metadata renames an action.
//   - tools/list leads with the one-line form of a namespace description; the registry keeps it whole.
//   - Monolith's own namespaces can be neither claimed nor removed through the door.

#include "Misc/AutomationTest.h"
#include "MonolithCoreTools.h"
#include "MonolithExternalTools.h"
#include "MonolithExternalToolsTestFixture.h"
#include "MonolithJsonUtils.h"
#include "MonolithToolRegistry.h"
#include "Blueprint/BlueprintExceptionInfo.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "UObject/Script.h"
#include "UObject/Stack.h"

#pragma region UMonolithExternalToolsTestFixture

FString UMonolithExternalToolsTestFixture::EchoQuery(const FString& Query, const int32 MaxResults)
{
	return FString::Printf(TEXT("{\"query\":\"%s\",\"max\":%d}"), *Query, MaxResults);
}

int32 UMonolithExternalToolsTestFixture::AddNumbers(const int32 A, const int32 B)
{
	return A + B;
}

int32 UMonolithExternalToolsTestFixture::BadOverride()
{
	return 0;
}

FString UMonolithExternalToolsTestFixture::ReturnText(const FString& Text)
{
	return Text;
}

FString UMonolithExternalToolsTestFixture::DescribeClass(UClass* Class)
{
	return GetNameSafe(Class);
}

FString UMonolithExternalToolsTestFixture::DescribeObject(UObject* Object)
{
	return Object ? Object->GetClass()->GetName() : FString(TEXT("None"));
}

UClass* UMonolithExternalToolsTestFixture::GetFixtureClass()
{
	return StaticClass();
}

void UMonolithExternalToolsTestFixture::SplitFlag(const FString& Name, const bool bUpperCase, FString& OutName, bool& bWasEmpty)
{
	OutName = bUpperCase ? Name.ToUpper() : Name;
	bWasEmpty = Name.IsEmpty();
}

FString UMonolithExternalToolsTestFixture::AlwaysFails()
{
	// What UKismetSystemLibrary::RaiseScriptError does; Engine exports that function from 5.8 only.
	if (FFrame* TopFrame = FFrame::GetThreadLocalTopStackFrame())
	{
		const FBlueprintExceptionInfo Info(EBlueprintExceptionType::UserRaisedError, FText::FromString(TEXT("fixture failure")));
		FBlueprintCoreDelegates::ThrowScriptException(TopFrame->Object, *TopFrame, Info);
	}
	return TEXT("{}");
}

void UMonolithExternalToolsTestFixture::NotATool()
{
}

#pragma endregion

#if WITH_DEV_AUTOMATION_TESTS

namespace MonolithExternalToolsTestDetail
{
	const TCHAR* const Namespace = TEXT("monolith_external_test");
	const TCHAR* const FixturePath = TEXT("/Script/MonolithCore.MonolithExternalToolsTestFixture");

	/** Registers the fixture for its lifetime, so a failed test never leaves the namespace behind. */
	struct FScopedFixture
	{
		int32 Count = 0;

		FScopedFixture()
		{
			Count = UMonolithExternalTools::RegisterToolClass(Namespace, FixturePath);
		}

		~FScopedFixture()
		{
			UMonolithExternalTools::UnregisterNamespace(Namespace);
		}
	};

	FMonolithActionResult Call(const TCHAR* Action, const TSharedPtr<FJsonObject>& Params = MakeShared<FJsonObject>())
	{
		return FMonolithToolRegistry::Get().ExecuteAction(Namespace, Action, Params);
	}

	TSharedPtr<FJsonObject> SchemaOf(const TCHAR* Action)
	{
		for (const FMonolithActionInfo& Info : FMonolithToolRegistry::Get().GetActions(Namespace))
		{
			if (Info.Action == Action)
			{
				return Info.ParamSchema;
			}
		}
		return nullptr;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMonolithExternalToolsRegisterTest,
	"Monolith.ExternalTools.Register",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMonolithExternalToolsRegisterTest::RunTest(const FString& /*Parameters*/)
{
	using namespace MonolithExternalToolsTestDetail;

	// BadOverride carries an unusable MonolithAction on purpose.
	AddExpectedError(TEXT("External tools: MonolithAction"), EAutomationExpectedErrorFlags::Contains, -1);

	FMonolithToolRegistry& Registry = FMonolithToolRegistry::Get();
	{
		const FScopedFixture Fixture;
		TestEqual(TEXT("every static UFUNCTION is registered"), Fixture.Count, 9);
		TestTrue(TEXT("namespace is listed"), Registry.GetNamespaces().Contains(Namespace));
		TestTrue(TEXT("action name is snake_case"), Registry.HasAction(Namespace, TEXT("echo_query")));
		TestFalse(TEXT("a non-static function is not a tool"), Registry.HasAction(Namespace, TEXT("not_a_tool")));

		TestTrue(TEXT("MonolithAction renames the action"), Registry.HasAction(Namespace, TEXT("sum")));
		TestFalse(TEXT("the derived name is replaced, not kept alongside"), Registry.HasAction(Namespace, TEXT("add_numbers")));
		TestTrue(TEXT("an unusable MonolithAction falls back to the derived name"), Registry.HasAction(Namespace, TEXT("bad_override")));

		const FString Purpose(TEXT("Fixture tools for the external-tools automation tests."));
		TestEqual(TEXT("the class comment is the namespace description"), Registry.GetNamespaceDescription(Namespace), Purpose);

		// tools/list leads with the one-line form, so a long description cannot crowd every listing.
		TestEqual(TEXT("a short description is its own tools/list lead"), FMonolithCoreTools::TerseDescription(Purpose), Purpose);
		const FString LongPurpose(TEXT("Says what the fixture namespace is for in a first sentence that runs well past the cap that tools/list applies to a namespace description, so that the trimmed form has to stop early. Only discover returns this second sentence."));
		const FString Lead = FMonolithCoreTools::TerseDescription(LongPurpose);
		TestTrue(TEXT("a long description is capped for tools/list"), Lead.Len() <= 153 && Lead.EndsWith(TEXT("...")));
		TestTrue(TEXT("the capped lead is the start of the description"), LongPurpose.StartsWith(Lead.LeftChop(3)));

		const TSharedPtr<FJsonObject> DiscoverParams = MakeShared<FJsonObject>();
		DiscoverParams->SetStringField(TEXT("namespace"), Namespace);
		const FMonolithActionResult Discovered = Registry.ExecuteAction(TEXT("monolith"), TEXT("discover"), DiscoverParams);
		if (TestTrue(TEXT("discover lists the namespace"), Discovered.bSuccess && Discovered.Result.IsValid()))
		{
			FString Described;
			Discovered.Result->TryGetStringField(TEXT("description"), Described);
			TestEqual(TEXT("discover returns the namespace description"), Described, Purpose);
		}

		for (const FMonolithActionInfo& Info : Registry.GetActions(Namespace))
		{
			if (Info.Action == TEXT("echo_query"))
			{
				TestEqual(TEXT("description joins the comment and its @return"), Info.Description,
					FString(TEXT("Echoes a query back on two lines. Returns: JSON object { query, max }.")));
				TestEqual(TEXT("UFUNCTION Category becomes the action category"), Info.Category, FString(TEXT("Fixture|Echo")));
			}
		}

		const TSharedPtr<FJsonObject> Schema = SchemaOf(TEXT("echo_query"));
		const TSharedPtr<FJsonObject>* Query = nullptr;
		const TSharedPtr<FJsonObject>* MaxResults = nullptr;
		if (TestTrue(TEXT("schema has query"), Schema.IsValid() && Schema->TryGetObjectField(TEXT("query"), Query))
			&& TestTrue(TEXT("schema has max_results"), Schema->TryGetObjectField(TEXT("max_results"), MaxResults)))
		{
			TestEqual(TEXT("query type"), (*Query)->GetStringField(TEXT("type")), FString(TEXT("string")));
			TestEqual(TEXT("query description"), (*Query)->GetStringField(TEXT("description")), FString(TEXT("Text to echo.")));
			TestTrue(TEXT("query is required"), (*Query)->GetBoolField(TEXT("required")));
			TestEqual(TEXT("max_results type"), (*MaxResults)->GetStringField(TEXT("type")), FString(TEXT("integer")));
			TestEqual(TEXT("max_results description spans lines"), (*MaxResults)->GetStringField(TEXT("description")), FString(TEXT("Cap on the result count.")));
			TestFalse(TEXT("a C++ default makes the param optional"), (*MaxResults)->GetBoolField(TEXT("required")));
			TestEqual(TEXT("max_results default"), (*MaxResults)->GetStringField(TEXT("default")), FString(TEXT("10")));

			const TArray<TSharedPtr<FJsonValue>>* Aliases = nullptr;
			if (TestTrue(TEXT("C++ name is an alias"), (*MaxResults)->TryGetArrayField(TEXT("aliases"), Aliases)) && Aliases->Num() == 1)
			{
				TestEqual(TEXT("alias value"), (*Aliases)[0]->AsString(), FString(TEXT("MaxResults")));
			}
		}

		const TSharedPtr<FJsonObject> FlagSchema = SchemaOf(TEXT("split_flag"));
		if (TestTrue(TEXT("split_flag has a schema"), FlagSchema.IsValid()))
		{
			TestTrue(TEXT("bool prefix is dropped"), FlagSchema->HasField(TEXT("upper_case")));
			TestFalse(TEXT("output params are not inputs"), FlagSchema->HasField(TEXT("out_name")));
		}
	}

	TestFalse(TEXT("namespace is gone after unregister"), Registry.GetNamespaces().Contains(Namespace));
	TestTrue(TEXT("its description goes with it"), Registry.GetNamespaceDescription(Namespace).IsEmpty());
	TestFalse(TEXT("a second unregister reports nothing to remove"), UMonolithExternalTools::UnregisterNamespace(Namespace));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMonolithExternalToolsCallTest,
	"Monolith.ExternalTools.Call",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMonolithExternalToolsCallTest::RunTest(const FString& /*Parameters*/)
{
	using namespace MonolithExternalToolsTestDetail;

	// The engine and the door both log the failures these calls provoke on purpose.
	AddExpectedError(TEXT("fixture failure"), EAutomationExpectedErrorFlags::Contains, -1);
	AddExpectedError(TEXT("External tools: MonolithAction"), EAutomationExpectedErrorFlags::Contains, -1);
	AddExpectedError(TEXT("MonolithNoSuchObject"), EAutomationExpectedErrorFlags::Contains, -1);

	const FScopedFixture Fixture;

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("query"), TEXT("clusters"));
		const FMonolithActionResult R = Call(TEXT("echo_query"), Params);
		if (TestTrue(TEXT("echo_query succeeds"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("a JSON-object string is the result itself"), R.Result->GetStringField(TEXT("query")), FString(TEXT("clusters")));
			TestEqual(TEXT("the C++ default applies"), static_cast<int32>(R.Result->GetNumberField(TEXT("max"))), 10);
		}
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("query"), TEXT("paths"));
		Params->SetNumberField(TEXT("MaxResults"), 3);
		const FMonolithActionResult R = Call(TEXT("echo_query"), Params);
		if (TestTrue(TEXT("the C++ param name is accepted"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("aliased value arrives"), static_cast<int32>(R.Result->GetNumberField(TEXT("max"))), 3);
		}
	}

	{
		const FMonolithActionResult R = Call(TEXT("echo_query"));
		TestFalse(TEXT("a missing required param fails"), R.bSuccess);
		TestEqual(TEXT("missing param code"), R.ErrorCode, FMonolithJsonUtils::ErrInvalidParams);
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetNumberField(TEXT("a"), 2);
		Params->SetNumberField(TEXT("b"), 3);
		const FMonolithActionResult R = Call(TEXT("sum"), Params);
		if (TestTrue(TEXT("sum succeeds"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("a plain return value lands under result"), static_cast<int32>(R.Result->GetNumberField(TEXT("result"))), 5);
		}
	}

	{
		const TSharedPtr<FJsonObject> Document = MakeShared<FJsonObject>();
		Document->SetNumberField(TEXT("weight"), 4);
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetObjectField(TEXT("text"), Document);
		const FMonolithActionResult R = Call(TEXT("return_text"), Params);
		if (TestTrue(TEXT("a string param accepts a JSON object"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("the object reached the function as its text"), static_cast<int32>(R.Result->GetNumberField(TEXT("weight"))), 4);
		}
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("text"), TEXT("plain words"));
		const FMonolithActionResult R = Call(TEXT("return_text"), Params);
		if (TestTrue(TEXT("return_text succeeds"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("plain text lands under result"), R.Result->GetStringField(TEXT("result")), FString(TEXT("plain words")));
		}
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("class"), FixturePath);
		const FMonolithActionResult R = Call(TEXT("describe_class"), Params);
		if (TestTrue(TEXT("an object param resolves a path"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("resolved class"), R.Result->GetStringField(TEXT("result")), FString(TEXT("MonolithExternalToolsTestFixture")));
		}
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("class"), TEXT("/Script/MonolithCore.MonolithNoSuchObject"));
		const FMonolithActionResult R = Call(TEXT("describe_class"), Params);
		TestFalse(TEXT("an unresolved object path fails"), R.bSuccess);
		TestEqual(TEXT("unresolved path code"), R.ErrorCode, FMonolithJsonUtils::ErrInvalidParams);
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("object"), TEXT("/Engine/BasicShapes/Cube"));
		const FMonolithActionResult R = Call(TEXT("describe_object"), Params);
		if (TestTrue(TEXT("an object param accepts a bare package path"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("the asset is found, not its package"), R.Result->GetStringField(TEXT("result")), FString(TEXT("StaticMesh")));
		}
	}

	{
		const FMonolithActionResult R = Call(TEXT("get_fixture_class"));
		if (TestTrue(TEXT("get_fixture_class succeeds"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("an object return is its path"), R.Result->GetStringField(TEXT("result")), FString(FixturePath));
		}
	}

	{
		const TSharedPtr<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("name"), TEXT("edge"));
		Params->SetBoolField(TEXT("upper_case"), true);
		const FMonolithActionResult R = Call(TEXT("split_flag"), Params);
		if (TestTrue(TEXT("split_flag succeeds"), R.bSuccess && R.Result.IsValid()))
		{
			TestEqual(TEXT("output params come back by name"), R.Result->GetStringField(TEXT("out_name")), FString(TEXT("EDGE")));
			TestFalse(TEXT("bool output drops its prefix"), R.Result->GetBoolField(TEXT("was_empty")));
		}
	}

	{
		const FMonolithActionResult R = Call(TEXT("always_fails"));
		TestFalse(TEXT("a raised script error fails the action"), R.bSuccess);
		TestTrue(TEXT("the raised message is the error"), R.ErrorMessage.Contains(TEXT("fixture failure")));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMonolithExternalToolsOwnershipTest,
	"Monolith.ExternalTools.Ownership",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMonolithExternalToolsOwnershipTest::RunTest(const FString& /*Parameters*/)
{
	using namespace MonolithExternalToolsTestDetail;

	AddExpectedError(TEXT("External tools:"), EAutomationExpectedErrorFlags::Contains, -1);

	FMonolithToolRegistry& Registry = FMonolithToolRegistry::Get();
	const int32 CoreActions = Registry.GetActions(TEXT("monolith")).Num();

	TestEqual(TEXT("the reserved namespace is refused"), UMonolithExternalTools::RegisterToolClass(TEXT("monolith"), FixturePath), 0);
	TestEqual(TEXT("an invalid namespace is refused"), UMonolithExternalTools::RegisterToolClass(TEXT("Bad-Namespace"), FixturePath), 0);
	TestEqual(TEXT("an unknown class registers nothing"), UMonolithExternalTools::RegisterToolClass(Namespace, TEXT("/Script/MonolithCore.MonolithNoSuchObject")), 0);
	TestFalse(TEXT("a refused class leaves no namespace"), Registry.GetNamespaces().Contains(Namespace));

	TestFalse(TEXT("a namespace the door does not own is not removed"), UMonolithExternalTools::UnregisterNamespace(TEXT("monolith")));
	TestEqual(TEXT("core actions are untouched"), Registry.GetActions(TEXT("monolith")).Num(), CoreActions);

	// A namespace a linked module registered directly is not the door's to extend.
	const TCHAR* const Linked = TEXT("monolith_external_linked_test");
	Registry.RegisterAction(Linked, TEXT("noop"), TEXT("Test action."),
		FMonolithActionHandler::CreateLambda([](const TSharedPtr<FJsonObject>&) { return FMonolithActionResult::Success(MakeShared<FJsonObject>()); }));
	TestEqual(TEXT("a linked module's namespace is refused"), UMonolithExternalTools::RegisterToolClass(Linked, FixturePath), 0);
	TestEqual(TEXT("the linked namespace keeps its one action"), Registry.GetActions(Linked).Num(), 1);
	Registry.UnregisterNamespace(Linked);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
