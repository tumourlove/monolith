// SPDX-License-Identifier: MIT
// UMonolithExternalTools: turns the static UFUNCTIONs of a class into registry actions, for plugins that
// cannot link MonolithCore.

#include "MonolithExternalTools.h"

#include "MonolithAssetUtils.h"
#include "MonolithJsonUtils.h"
#include "MonolithToolRegistry.h"

#include "Blueprint/BlueprintExceptionInfo.h"
#include "JsonObjectConverter.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/Script.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/Stack.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

namespace MonolithExternalToolsDetail
{
	/** Namespaces registered through the door: the only ones it may extend or remove. Game thread only. */
	TSet<FString>& OwnedNamespaces()
	{
		static TSet<FString> Namespaces;
		return Namespaces;
	}

	bool IsSnakeCase(const FString& Name)
	{
		if (Name.IsEmpty() || !FChar::IsLower(Name[0]))
		{
			return false;
		}
		for (const TCHAR Char : Name)
		{
			if (!FChar::IsLower(Char) && !FChar::IsDigit(Char) && Char != TEXT('_'))
			{
				return false;
			}
		}
		return true;
	}

	bool IsValidNamespace(const FString& Namespace, FString& OutReason)
	{
		if (!IsSnakeCase(Namespace))
		{
			OutReason = TEXT("a namespace is lowercase [a-z0-9_] starting with a letter");
			return false;
		}
		// Reserved even when the core tools are not registered (commandlets): tools/list special-cases it.
		if (Namespace == TEXT("monolith"))
		{
			OutReason = TEXT("'monolith' is reserved");
			return false;
		}
		return true;
	}

	/** GetNodeSchema -> get_node_schema, XPosition -> x_position, IKRigName -> ik_rig_name. */
	FString ToSnakeCase(const FString& Name)
	{
		FString Out;
		Out.Reserve(Name.Len() + 8);
		for (int32 Index = 0; Index < Name.Len(); ++Index)
		{
			const TCHAR Char = Name[Index];
			if (FChar::IsUpper(Char) && Index > 0)
			{
				const TCHAR Previous = Name[Index - 1];
				const bool bNextIsLower = Index + 1 < Name.Len() && FChar::IsLower(Name[Index + 1]);
				const bool bWordStart = FChar::IsLower(Previous);
				const bool bAcronymEnd = (FChar::IsUpper(Previous) || FChar::IsDigit(Previous)) && bNextIsLower;
				if (bWordStart || bAcronymEnd)
				{
					Out.AppendChar(TEXT('_'));
				}
			}
			Out.AppendChar(FChar::ToLower(Char));
		}
		return Out;
	}

	/** Same split the Blueprint graph makes: a non-const reference without UPARAM(ref) is an output. */
	bool IsInputParam(const FProperty* Property)
	{
		return Property->HasAnyPropertyFlags(CPF_Parm)
			&& !Property->HasAnyPropertyFlags(CPF_ReturnParm)
			&& (!Property->HasAnyPropertyFlags(CPF_OutParm) || Property->HasAnyPropertyFlags(CPF_ReferenceParm));
	}

	bool IsOutputParam(const FProperty* Property)
	{
		return Property->HasAnyPropertyFlags(CPF_Parm) && !IsInputParam(Property);
	}

	FString ParamKey(const FProperty* Property)
	{
		FString Name = Property->GetName();
		if (Property->IsA<FBoolProperty>() && Name.Len() > 1 && Name[0] == TEXT('b') && FChar::IsUpper(Name[1]))
		{
			Name.RightChopInline(1);
		}
		return ToSnakeCase(Name);
	}

	/** The MonolithAction metadata when the function carries a usable one, else the snake_case of its name. */
	FString ActionName(const UFunction* Function)
	{
		const FString& Override = Function->GetMetaData(TEXT("MonolithAction"));
		if (Override.IsEmpty())
		{
			return ToSnakeCase(Function->GetName());
		}
		if (!IsSnakeCase(Override))
		{
			UE_LOG(LogMonolith, Warning, TEXT("External tools: MonolithAction '%s' on %s ignored, an action name is lowercase [a-z0-9_] starting with a letter."),
				*Override, *Function->GetName());
			return ToSnakeCase(Function->GetName());
		}
		return Override;
	}

	FString DefaultMetaKey(const FProperty* Property)
	{
		return TEXT("CPP_Default_") + Property->GetName();
	}

	const TCHAR* SchemaType(const FProperty* Property)
	{
		if (Property->IsA<FBoolProperty>())
		{
			return TEXT("boolean");
		}
		if (const FNumericProperty* Numeric = CastField<FNumericProperty>(Property))
		{
			if (Numeric->IsEnum())
			{
				return TEXT("string");
			}
			return Numeric->IsInteger() ? TEXT("integer") : TEXT("number");
		}
		if (Property->IsA<FArrayProperty>() || Property->IsA<FSetProperty>())
		{
			return TEXT("array");
		}
		if (Property->IsA<FStructProperty>() || Property->IsA<FMapProperty>())
		{
			return TEXT("object");
		}
		return TEXT("string");
	}

	struct FParsedToolTip
	{
		FString Summary;
		FString Returns;
		TMap<FString, FString> Params;
	};

	/** Splits a function comment into its prose and its @param / @return lines; other tags are dropped. */
	FParsedToolTip ParseToolTip(const FString& ToolTip)
	{
		FParsedToolTip Out;
		TArray<FString> Lines;
		ToolTip.ParseIntoArrayLines(Lines, false);

		FString CurrentParam;
		enum class ESection : uint8 { Summary, Param, Returns, Ignored };
		ESection Section = ESection::Summary;

		const auto Append = [](FString& Target, const FString& Text)
		{
			if (Text.IsEmpty())
			{
				return;
			}
			if (!Target.IsEmpty())
			{
				Target.AppendChar(TEXT(' '));
			}
			Target += Text;
		};

		for (FString& Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (Line.StartsWith(TEXT("@param"), ESearchCase::CaseSensitive))
			{
				const FString Rest = Line.Mid(6).TrimStart();
				FString Text;
				if (!Rest.Split(TEXT(" "), &CurrentParam, &Text))
				{
					CurrentParam = Rest;
				}
				Out.Params.FindOrAdd(CurrentParam) = Text.TrimStart();
				Section = ESection::Param;
			}
			else if (Line.StartsWith(TEXT("@return"), ESearchCase::CaseSensitive))
			{
				FString Rest = Line.Mid(7);
				Rest.RemoveFromStart(TEXT("s"), ESearchCase::CaseSensitive);
				Out.Returns = Rest.TrimStart();
				Section = ESection::Returns;
			}
			else if (Line.StartsWith(TEXT("@")))
			{
				Section = ESection::Ignored;
			}
			else if (Section == ESection::Summary)
			{
				Append(Out.Summary, Line);
			}
			else if (Section == ESection::Param)
			{
				Append(Out.Params.FindOrAdd(CurrentParam), Line);
			}
			else if (Section == ESection::Returns)
			{
				Append(Out.Returns, Line);
			}
		}
		return Out;
	}

	TSharedPtr<FJsonObject> BuildParamSchema(const UFunction* Function, const FParsedToolTip& ToolTip)
	{
		TSharedPtr<FJsonObject> Schema = MakeShared<FJsonObject>();
		for (TFieldIterator<FProperty> It(Function); It; ++It)
		{
			const FProperty* Property = *It;
			if (!IsInputParam(Property))
			{
				continue;
			}

			const FString NativeName = Property->GetName();
			const FString Key = ParamKey(Property);

			FString Description = ToolTip.Params.FindRef(NativeName);
			if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(Property))
			{
				Description = FString::Printf(TEXT("Object path (%s). %s"), *ObjectProperty->PropertyClass->GetName(), *Description).TrimEnd();
			}

			TSharedPtr<FJsonObject> Param = MakeShared<FJsonObject>();
			Param->SetStringField(TEXT("type"), SchemaType(Property));
			Param->SetStringField(TEXT("description"), Description);

			const FString DefaultKey = DefaultMetaKey(Property);
			const bool bHasDefault = Function->HasMetaData(*DefaultKey);
			Param->SetBoolField(TEXT("required"), !bHasDefault);
			if (bHasDefault)
			{
				Param->SetStringField(TEXT("default"), Function->GetMetaData(*DefaultKey));
			}
			if (Key != NativeName)
			{
				Param->SetArrayField(TEXT("aliases"), { MakeShared<FJsonValueString>(NativeName) });
			}
			Schema->SetObjectField(Key, Param);
		}
		return Schema;
	}

	FString ToCondensedString(const TSharedPtr<FJsonValue>& Value)
	{
		FString Out;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
		if (Value->Type == EJson::Object)
		{
			FJsonSerializer::Serialize(Value->AsObject().ToSharedRef(), Writer);
		}
		else
		{
			FJsonSerializer::Serialize(Value->AsArray(), Writer);
		}
		return Out;
	}

	/**
	 * Finds or loads an object by path. An exact object path (a class, a subobject, an asset named in full)
	 * resolves as given; anything else is read as an asset path in the forms FMonolithAssetUtils accepts.
	 */
	UObject* ResolveObjectPath(const FString& Path, const UClass* ExpectedClass)
	{
		const FSoftObjectPath SoftPath(Path);
		UObject* Found = SoftPath.ResolveObject();
		if (!Found)
		{
			Found = StaticLoadObject(UObject::StaticClass(), nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet);
		}
		if (!Found)
		{
			// A subobject of a package the load above brought in.
			Found = SoftPath.ResolveObject();
		}

		// A bare package path finds the package, not its asset. The asset helper drops a ":SubObject" suffix,
		// so subobject paths stay exact.
		const bool bWantsAsset = !Found || (Found->IsA<UPackage>() && !ExpectedClass->IsChildOf(UPackage::StaticClass()));
		if (bWantsAsset && !Path.Contains(TEXT(":")))
		{
			if (UObject* Asset = FMonolithAssetUtils::LoadAssetByPath(Path))
			{
				return Asset;
			}
		}
		return Found;
	}

	bool ImportParam(FProperty* Property, void* ValuePtr, const TSharedPtr<FJsonValue>& Value, FString& OutFailure)
	{
		// Tools that take a document as a string get it whether the client sends the JSON itself or its text.
		if (const FStrProperty* StringProperty = CastField<FStrProperty>(Property))
		{
			if (Value->Type == EJson::Object || Value->Type == EJson::Array)
			{
				StringProperty->SetPropertyValue(ValuePtr, ToCondensedString(Value));
				return true;
			}
		}

		// An object reference is a path to an existing object; the converter would instantiate from a JSON object.
		if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(Property))
		{
			FString Path;
			if (Value->TryGetString(Path))
			{
				UObject* Resolved = nullptr;
				if (!Path.IsEmpty() && Path != TEXT("None"))
				{
					Resolved = ResolveObjectPath(Path, ObjectProperty->PropertyClass);
					if (!Resolved)
					{
						OutFailure = FString::Printf(TEXT("no object at '%s'"), *Path);
						return false;
					}
					const FClassProperty* ClassProperty = CastField<FClassProperty>(Property);
					const UClass* ResolvedClass = Cast<UClass>(Resolved);
					const bool bRightType = ClassProperty
						? (ResolvedClass && ResolvedClass->IsChildOf(ClassProperty->MetaClass))
						: Resolved->IsA(ObjectProperty->PropertyClass);
					if (!bRightType)
					{
						const FString Expected = ClassProperty
							? FString::Printf(TEXT("class derived from %s"), *ClassProperty->MetaClass->GetName())
							: ObjectProperty->PropertyClass->GetName();
						OutFailure = FString::Printf(TEXT("'%s' is a %s, expected a %s"), *Path, *Resolved->GetClass()->GetName(), *Expected);
						return false;
					}
				}
				ObjectProperty->SetObjectPropertyValue(ValuePtr, Resolved);
				return true;
			}
		}

		FText Reason;
		if (!FJsonObjectConverter::JsonValueToUProperty(Value, Property, ValuePtr, 0, 0, false, &Reason))
		{
			OutFailure = Reason.IsEmpty()
				? FString::Printf(TEXT("the value does not convert to %s"), *Property->GetCPPType())
				: Reason.ToString();
			return false;
		}
		return true;
	}

	TSharedPtr<FJsonValue> ExportValue(FProperty* Property, const void* ValuePtr)
	{
		if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(Property))
		{
			const UObject* Object = ObjectProperty->GetObjectPropertyValue(ValuePtr);
			if (!Object)
			{
				return MakeShared<FJsonValueNull>();
			}
			return MakeShared<FJsonValueString>(Object->GetPathName());
		}

		// A string that holds a JSON array is returned as that array rather than as its text.
		if (const FStrProperty* StringProperty = CastField<FStrProperty>(Property))
		{
			const FString& Text = StringProperty->GetPropertyValue(ValuePtr);
			if (Text.TrimStart().StartsWith(TEXT("[")))
			{
				TArray<TSharedPtr<FJsonValue>> Array;
				if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Array))
				{
					return MakeShared<FJsonValueArray>(Array);
				}
			}
			return MakeShared<FJsonValueString>(Text);
		}

		const TSharedPtr<FJsonValue> Value = FJsonObjectConverter::UPropertyToJsonValue(Property, ValuePtr);
		if (!Value.IsValid())
		{
			return MakeShared<FJsonValueNull>();
		}
		return Value;
	}

	/** Collects UserRaisedError script exceptions (UKismetSystemLibrary::RaiseScriptError) for its lifetime: the tool author's way to fail a call. */
	struct FScriptErrorCapture
	{
		TArray<FString> Errors;

		FScriptErrorCapture()
		{
			Handle = FBlueprintCoreDelegates::OnScriptException.AddRaw(this, &FScriptErrorCapture::OnScriptException);
		}

		~FScriptErrorCapture()
		{
			FBlueprintCoreDelegates::OnScriptException.Remove(Handle);
		}

		FScriptErrorCapture(const FScriptErrorCapture&) = delete;
		FScriptErrorCapture& operator=(const FScriptErrorCapture&) = delete;

	private:
		void OnScriptException(const UObject* /*ActiveObject*/, const FFrame& /*StackFrame*/, const FBlueprintExceptionInfo& Info)
		{
			if (Info.GetType() == EBlueprintExceptionType::UserRaisedError)
			{
				Errors.Add(Info.GetDescription().ToString());
			}
		}

		FDelegateHandle Handle;
	};

	FMonolithActionResult InvokeTool(const TWeakObjectPtr<UClass>& WeakClass, const FName FunctionName, const TSharedPtr<FJsonObject>& Params)
	{
		if (!IsInGameThread())
		{
			return FMonolithActionResult::Error(TEXT("External tools run on the game thread only."), FMonolithJsonUtils::ErrInternalError);
		}

		// Resolved per call: a hot reload replaces the UFunction, and the owning plugin may be gone.
		UClass* Class = WeakClass.Get();
		UFunction* Function = Class ? Class->FindFunctionByName(FunctionName, EIncludeSuperFlag::ExcludeSuper) : nullptr;
		if (!Function || !Function->HasAnyFunctionFlags(FUNC_Static))
		{
			return FMonolithActionResult::Error(
				FString::Printf(TEXT("External tool '%s' is no longer available: the plugin that registered it was unloaded or changed."), *FunctionName.ToString()),
				FMonolithJsonUtils::ErrMethodNotFound);
		}

		FStructOnScope Frame(Function);
		uint8* Memory = Frame.GetStructMemory();

		for (TFieldIterator<FProperty> It(Function); It; ++It)
		{
			FProperty* Property = *It;
			if (!IsInputParam(Property))
			{
				continue;
			}

			const FString Key = ParamKey(Property);
			const TSharedPtr<FJsonValue> Value = Params.IsValid() ? Params->TryGetField(Key) : nullptr;
			if (!Value.IsValid() || Value->IsNull())
			{
				const FString& Default = Function->GetMetaData(*DefaultMetaKey(Property));
				if (!Default.IsEmpty())
				{
					Property->ImportText_InContainer(*Default, Memory, nullptr, PPF_None);
				}
				continue;
			}

			FString Failure;
			if (!ImportParam(Property, Property->ContainerPtrToValuePtr<void>(Memory), Value, Failure))
			{
				return FMonolithActionResult::Error(
					FString::Printf(TEXT("Invalid param '%s': %s."), *Key, *Failure),
					FMonolithJsonUtils::ErrInvalidParams);
			}
		}

		TArray<FString> ScriptErrors;
		{
			FScriptErrorCapture Capture;
			Class->GetDefaultObject()->ProcessEvent(Function, Memory);
			ScriptErrors = MoveTemp(Capture.Errors);
		}
		if (ScriptErrors.Num() > 0)
		{
			return FMonolithActionResult::Error(FString::Join(ScriptErrors, TEXT("\n")), FMonolithJsonUtils::ErrInternalError);
		}

		TArray<FProperty*> Outputs;
		for (TFieldIterator<FProperty> It(Function); It; ++It)
		{
			if (IsOutputParam(*It))
			{
				Outputs.Add(*It);
			}
		}

		// A lone string that holds a JSON object is the tool's own structured result.
		if (Outputs.Num() == 1)
		{
			if (const FStrProperty* StringProperty = CastField<FStrProperty>(Outputs[0]))
			{
				const FString& Text = StringProperty->GetPropertyValue_InContainer(Memory);
				if (Text.TrimStart().StartsWith(TEXT("{")))
				{
					TSharedPtr<FJsonObject> Parsed;
					if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Parsed) && Parsed.IsValid())
					{
						return FMonolithActionResult::Success(Parsed);
					}
				}
			}
		}

		TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
		for (FProperty* Output : Outputs)
		{
			const FString Key = Output->HasAnyPropertyFlags(CPF_ReturnParm) ? FString(TEXT("result")) : ParamKey(Output);
			Result->SetField(Key, ExportValue(Output, Output->ContainerPtrToValuePtr<void>(Memory)));
		}
		return FMonolithActionResult::Success(Result);
	}
}

int32 UMonolithExternalTools::RegisterToolClass(const FString& Namespace, const FString& ClassPath)
{
	using namespace MonolithExternalToolsDetail;

	if (!IsInGameThread())
	{
		UE_LOG(LogMonolith, Warning, TEXT("External tools: RegisterToolClass('%s') refused, it must run on the game thread."), *Namespace);
		return 0;
	}

	FString Reason;
	if (!IsValidNamespace(Namespace, Reason))
	{
		UE_LOG(LogMonolith, Warning, TEXT("External tools: namespace '%s' refused, %s."), *Namespace, *Reason);
		return 0;
	}

	FMonolithToolRegistry& Registry = FMonolithToolRegistry::Get();
	if (!OwnedNamespaces().Contains(Namespace) && Registry.GetNamespaces().Contains(Namespace))
	{
		UE_LOG(LogMonolith, Warning, TEXT("External tools: namespace '%s' refused, it belongs to Monolith or to a module that links it."), *Namespace);
		return 0;
	}

	UClass* Class = FindObject<UClass>(nullptr, *ClassPath);
	if (!Class)
	{
		Class = LoadObject<UClass>(nullptr, *ClassPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
	}
	if (!Class)
	{
		UE_LOG(LogMonolith, Warning, TEXT("External tools: class '%s' not found, nothing registered in '%s'."), *ClassPath, *Namespace);
		return 0;
	}

	int32 Count = 0;
	const TWeakObjectPtr<UClass> WeakClass(Class);
	for (TFieldIterator<UFunction> It(Class, EFieldIteratorFlags::ExcludeSuper); It; ++It)
	{
		const UFunction* Function = *It;
		if (!Function->HasAnyFunctionFlags(FUNC_Static))
		{
			continue;
		}

		const FParsedToolTip ToolTip = ParseToolTip(Function->GetMetaData(TEXT("ToolTip")));
		FString Description = ToolTip.Summary.IsEmpty() ? Function->GetName() : ToolTip.Summary;
		if (!ToolTip.Returns.IsEmpty())
		{
			Description += TEXT(" Returns: ") + ToolTip.Returns;
		}

		const FName FunctionName = Function->GetFName();
		Registry.RegisterAction(
			Namespace,
			ActionName(Function),
			Description,
			FMonolithActionHandler::CreateLambda([WeakClass, FunctionName](const TSharedPtr<FJsonObject>& Params)
			{
				return MonolithExternalToolsDetail::InvokeTool(WeakClass, FunctionName, Params);
			}),
			BuildParamSchema(Function, ToolTip),
			Function->GetMetaData(TEXT("Category")));
		++Count;
	}

	if (Count == 0)
	{
		UE_LOG(LogMonolith, Warning, TEXT("External tools: class '%s' declares no static UFUNCTION, nothing registered in '%s'."), *ClassPath, *Namespace);
		return 0;
	}

	// The class comment says what the namespace is for; the first class to bring one sets it.
	if (Registry.GetNamespaceDescription(Namespace).IsEmpty())
	{
		Registry.SetNamespaceDescription(Namespace, ParseToolTip(Class->GetMetaData(TEXT("ToolTip"))).Summary);
	}

	OwnedNamespaces().Add(Namespace);
	UE_LOG(LogMonolith, Log, TEXT("External tools: registered %d action(s) from '%s' in namespace '%s'."), Count, *ClassPath, *Namespace);
	return Count;
}

bool UMonolithExternalTools::UnregisterNamespace(const FString& Namespace)
{
	using namespace MonolithExternalToolsDetail;

	if (!IsInGameThread() || !OwnedNamespaces().Contains(Namespace))
	{
		return false;
	}

	FMonolithToolRegistry::Get().UnregisterNamespace(Namespace);
	OwnedNamespaces().Remove(Namespace);
	return true;
}
