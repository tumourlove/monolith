// SPDX-License-Identifier: MIT
#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "MonolithExternalTools.generated.h"

/**
 * Link-free door into FMonolithToolRegistry.
 *
 * A plugin that cannot depend on Monolith (a FAB binary, an optional peer) finds this class by path and calls it
 * through reflection. Nothing is linked, so the plugin loads the same with or without Monolith:
 *
 *   if (UClass* Door = FindObject<UClass>(nullptr, TEXT("/Script/MonolithCore.MonolithExternalTools")))
 *   {
 *       Door->GetDefaultObject()->CallFunctionByNameWithArguments(
 *           TEXT("RegisterToolClass myns /Script/MyModule.MyToolLibrary"), *GLog, nullptr, true);
 *   }
 *
 * Modules that do link MonolithCore keep using FMonolithToolRegistry::RegisterAction directly.
 * Both functions must run on the game thread.
 */
UCLASS()
class MONOLITHCORE_API UMonolithExternalTools : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/**
	 * Registers every static UFUNCTION declared on a class as an action of a namespace, callable as
	 * <Namespace>_query. Action and param names are the snake_case of the C++ names (the C++ param name stays
	 * accepted as an alias), descriptions come from the function comment and its @param / @return lines, a param
	 * with a C++ default is optional, and the UFUNCTION Category becomes the action category. UHT records defaults
	 * only for BlueprintCallable or Exec functions (and meta = (AICallable) from 5.8); elsewhere the param stays
	 * required. A function may name its action itself with meta = (MonolithAction = "my_action"). The class
	 * comment becomes the namespace description (the first class registered in a namespace sets it): say there
	 * what the tools are for and when to use them. monolith_discover returns it whole; the <Namespace>_query tool
	 * description carries only its first sentence, 150 chars at most, so make that sentence stand on its own.
	 *
	 * An FString return holding a JSON object becomes the action result as is; anything else is returned under
	 * "result". A UKismetSystemLibrary::RaiseScriptError raised during the call fails the action with that message
	 * (Engine exports that function from 5.8 only; on 5.7 call FBlueprintCoreDelegates::ThrowScriptException with
	 * EBlueprintExceptionType::UserRaisedError).
	 *
	 * @param Namespace Lowercase [a-z0-9_], starting with a letter. A namespace Monolith or a linked module already
	 *                  owns is refused; several classes may share one namespace registered through this door.
	 * @param ClassPath Path of the class, e.g. /Script/MyModule.MyToolLibrary.
	 * @return Number of actions registered; 0 when the namespace or the class is refused (the log says why).
	 */
	UFUNCTION()
	static int32 RegisterToolClass(const FString& Namespace, const FString& ClassPath);

	/**
	 * Removes a namespace registered through RegisterToolClass, typically from the owning module's ShutdownModule.
	 * @return False when the namespace was not registered through this door; Monolith's own namespaces are never touched.
	 */
	UFUNCTION()
	static bool UnregisterNamespace(const FString& Namespace);
};
