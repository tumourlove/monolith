// SPDX-License-Identifier: MIT
#include "MonolithSourceIndexer.h"
#include "MonolithReferenceBuilder.h"
#include "MonolithSourceDatabase.h"
#include "MonolithSourceSchema.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/SecureHash.h"
#include "SQLiteDatabase.h"

namespace MonolithProjectRefresh
{
	struct FInput
	{
		FString Path;
		FString Digest;
		int64 ModuleId = 0;
		int64 Id = 0;
	};

	static bool HashFile(const FString& Path, FString& Digest)
	{
		TArray<uint8> Data;
		if (!FFileHelper::LoadFileToArray(Data, *Path)) return false;
		Digest = FMD5::HashBytes(Data.GetData(), Data.Num());
		return true;
	}

	// Cache exact name probes, including misses and short-name fallbacks. A new
	// definition can change an untouched caller just as a removed one can.
	static bool NeedsRelink(const FString& Lookups, const TMap<FString, int64>& Symbols)
	{
		TArray<FString> Lines;
		Lookups.ParseIntoArray(Lines, TEXT("\n"));
		for (const FString& Line : Lines)
		{
			FString Name, Id;
			if (!Line.Split(TEXT("\t"), &Name, &Id) || Symbols.FindRef(Name) != FCString::Atoi64(*Id))
				return true;
		}
		return false;
	}
}

bool FMonolithSourceIndexer::RefreshProject(FMonolithSourceDatabase& DB)
{
	using namespace MonolithProjectRefresh;
	using EStep = ESQLitePreparedStatementStepResult;
	// Private writer, never the subsystem's reader. The outer transaction covers
	// the cache and the searchable rows, including reference and inheritance repair.
	FScopeLock Lock(&DB.GetLock());
	FSQLiteDatabase& Sql = *DB.GetRawHandle();
	const double Start = FPlatformTime::Seconds();
	TArray<FModuleEntry> Modules;
	DiscoverProjectModules(Modules);
	// The resolver keeps the first definition for a name. Directory enumeration
	// order can change between runs, rebinding unrelated callers. Keep project
	// modules first and sort within each extension group (headers before bodies).
	Modules.Sort([](const FModuleEntry& A, const FModuleEntry& B)
	{
		if ((A.Type == TEXT("Project")) != (B.Type == TEXT("Project")))
			return A.Type == TEXT("Project");
		return A.Path.Compare(B.Path, ESearchCase::CaseSensitive) < 0;
	});
	TArray<FInput> Inputs;
	TSet<FString> Seen;
	TSet<int64> Keep;
	const FString Generation = FString::Printf(TEXT("1/%d/%s"), MonolithSourceSchema::ParserVersion, *ProjectPath);
	const bool bWarm = DB.GetMeta(TEXT("project_generation")) == Generation;
	if (!Sql.Execute(TEXT("CREATE TABLE IF NOT EXISTS project_cache (file_id INTEGER PRIMARY KEY, digest TEXT, bases TEXT, probes TEXT);"))
		|| !Sql.Execute(TEXT("CREATE TEMP TABLE retained (id INTEGER PRIMARY KEY);"))
		|| !Sql.Execute(TEXT("CREATE TEMP TABLE relink (id INTEGER PRIMARY KEY);"))
		|| !Sql.Execute(TEXT("CREATE TEMP TABLE active_modules (id INTEGER PRIMARY KEY);"))) return false;

	FSQLitePreparedStatement Find;
	if (!Find.Create(Sql, TEXT("SELECT f.id FROM files f JOIN project_cache c ON c.file_id=f.id ")
		TEXT("WHERE f.path=? AND f.module_id=? AND c.digest=?;"))) return false;
	for (const FModuleEntry& Module : Modules)
	{
		if (bShouldStop) return false;
		const int64 ModuleId = DB.InsertModule(Module.Name, Module.Path, Module.Type, Module.BuildCsPath);
		if (!ModuleId || !Sql.Execute(*FString::Printf(TEXT("INSERT OR IGNORE INTO active_modules VALUES(%lld);"), ModuleId))) return false;
		TArray<FString> Paths;
		for (const TCHAR* Pattern : { TEXT("*.h"), TEXT("*.cpp"), TEXT("*.inl") })
		{
			TArray<FString> Group;
			IFileManager::Get().FindFilesRecursive(Group, *Module.Path, Pattern, true, false);
			Group.Sort([](const FString& A, const FString& B)
			{
				return A.Compare(B, ESearchCase::CaseSensitive) < 0;
			});
			Paths.Append(MoveTemp(Group));
		}
		for (const FString& Path : Paths)
		{
			if (Seen.Contains(Path)) continue;
			Seen.Add(Path);
			FInput& Input = Inputs.AddDefaulted_GetRef();
			Input.Path = Path;
			Input.ModuleId = ModuleId;
			if (bShouldStop || !HashFile(Path, Input.Digest)) return false;
			if (!bWarm) continue;
			Find.Reset();
			Find.SetBindingValueByIndex(1, Path);
			Find.SetBindingValueByIndex(2, ModuleId);
			Find.SetBindingValueByIndex(3, Input.Digest);
			const EStep Step = Find.Step();
			if (Step == EStep::Row)
			{
				Find.GetColumnValueByIndex(0, Input.Id);
				Keep.Add(Input.Id);
			}
			else if (Step != EStep::Done) return false;
		}
	}
	Find.Destroy();

	// These tables have no file_id index. After the first migration we only
	// inspect rows inserted after the project boundary, still checking ownership.
	int64 Chunks = bWarm ? FCString::Atoi64(*DB.GetMeta(TEXT("project_chunks_after"))) : 0;
	int64 Refs = bWarm ? FCString::Atoi64(*DB.GetMeta(TEXT("project_refs_after"))) : 0;
	int64 Includes = bWarm ? FCString::Atoi64(*DB.GetMeta(TEXT("project_includes_after"))) : 0;
	const TArray<FString> Roots = { ProjectPath / TEXT("Source"), ProjectPath / TEXT("Plugins") };
	const int32 Removed = DB.PurgeFilesUnderPaths(Roots, &Keep, Chunks, Refs, Includes);
	if (Removed < 0 || bShouldStop) return false;
	const int32 Changed = Inputs.Num() - Keep.Num();
	UE_LOG(LogMonolithSource, Log, TEXT("Project refresh: %d retained, %d new or edited, %d old files removed (%.2fs)"),
		Keep.Num(), Changed, Removed, FPlatformTime::Seconds() - Start);
	if (bWarm && !Removed && !Changed) return true;

	if (!bWarm)
	{
		FSQLitePreparedStatement Bounds;
		if (!Bounds.Create(Sql, TEXT("SELECT IFNULL((SELECT rowid FROM source_fts ORDER BY rowid DESC LIMIT 1),0), ")
			TEXT("IFNULL(MAX(id),0), (SELECT IFNULL(MAX(id),0) FROM includes) FROM \"references\";"))
			|| Bounds.Step() != EStep::Row) return false;
		Bounds.GetColumnValueByIndex(0, Chunks);
		Bounds.GetColumnValueByIndex(1, Refs);
		Bounds.GetColumnValueByIndex(2, Includes);
		DB.SetMeta(TEXT("project_chunks_after"), LexToString(Chunks));
		DB.SetMeta(TEXT("project_refs_after"), LexToString(Refs));
		DB.SetMeta(TEXT("project_includes_after"), LexToString(Includes));
		DB.SetMeta(TEXT("project_generation"), Generation);
	}

	// Replay retained definitions in discovery order alongside new definitions.
	// Otherwise a retained forward declaration can mask a newly edited definition.
	if (DB.LoadExistingSymbols(SymbolNameToId, ClassNameToId, SymbolSpans, ClassSpans, true) < 0) return false;
	FSQLitePreparedStatement Existing, Save, Read;
	if (!Existing.Create(Sql, TEXT("SELECT id,name,qualified_name,kind,line_start,line_end FROM symbols WHERE file_id=? ORDER BY id;"))
		|| !Save.Create(Sql, TEXT("INSERT INTO project_cache(file_id,digest,bases) VALUES(?,?,?);"))
		|| !Read.Create(Sql, TEXT("SELECT bases FROM project_cache WHERE file_id=?;"))) return false;
	int32 RetainedSymbols = 0;
	for (FInput& Input : Inputs)
	{
		if (bShouldStop) return false;
		if (!Input.Id)
		{
			FString Bases;
			const int32 Count = IndexCppFile(Input.Path, Input.ModuleId, DB, &Input.Id, &Bases);
			if (Count < 0 || DB.HasWriteError()) return false;
			Save.Reset();
			Save.SetBindingValueByIndex(1, Input.Id);
			Save.SetBindingValueByIndex(2, Input.Digest);
			Save.SetBindingValueByIndex(3, Bases);
			if (Save.Step() != EStep::Done) return false;
			TotalFilesProcessed++;
			TotalSymbolsExtracted += Count;
			continue;
		}

		Existing.Reset();
		Existing.SetBindingValueByIndex(1, Input.Id);
		EStep Step;
		while ((Step = Existing.Step()) == EStep::Row)
		{
			int64 Id;
			int32 First, Last;
			FString Name, Qualified, Kind;
			Existing.GetColumnValueByIndex(0, Id);
			Existing.GetColumnValueByIndex(1, Name);
			Existing.GetColumnValueByIndex(2, Qualified);
			Existing.GetColumnValueByIndex(3, Kind);
			Existing.GetColumnValueByIndex(4, First);
			Existing.GetColumnValueByIndex(5, Last);
			UpdateSymbolMap(Name, Id, First, Last);
			if (Qualified != Name) UpdateSymbolMap(Qualified, Id, First, Last);
			if (Kind == TEXT("class") || Kind == TEXT("struct")) UpdateClassMap(Name, Id, First, Last);
			++RetainedSymbols;
		}
		if (Step != EStep::Done) return false;
		Read.Reset();
		Read.SetBindingValueByIndex(1, Input.Id);
		if (Read.Step() != EStep::Row) return false;
		FString Bases;
		Read.GetColumnValueByIndex(0, Bases);
		TArray<FString> Lines;
		Bases.ParseIntoArray(Lines, TEXT("\n"));
		for (const FString& Line : Lines)
		{
			FString Child, Parent;
			if (!Line.Split(TEXT("\t"), &Child, &Parent)) return false;
			PendingBaseClasses.FindOrAdd(Child).Add(Parent);
		}
	}
	Read.Destroy();
	UE_LOG(LogMonolithSource, Log, TEXT("Project refresh: symbol pass complete after %.2fs"), FPlatformTime::Seconds() - Start);
	// A newly introduced definition can replace a retained forward declaration.
	// Rebuild the small set of project-owned edges even if neither endpoint vanished.
	if (!Keep.IsEmpty() && !Sql.Execute(TEXT("DELETE FROM inheritance WHERE child_id IN ")
		TEXT("(SELECT id FROM symbols INDEXED BY idx_symbols_file_id WHERE file_id IN (SELECT id FROM retained) AND kind IN ('class','struct'));"))) return false;
	for (const auto& Pair : PendingBaseClasses)
	{
		const int64 Child = ClassNameToId.FindRef(Pair.Key);
		for (const FString& Base : Pair.Value)
		{
			const int64 Parent = ClassNameToId.FindRef(Base);
			if (Child && Parent) DB.InsertInheritance(Child, Parent);
		}
	}

	// Rebind out-of-line members whose owner moved to a different symbol id.
	if (!Keep.IsEmpty() && !Sql.Execute(TEXT("UPDATE symbols AS s INDEXED BY idx_symbols_file_id SET parent_symbol_id=(SELECT p.id FROM symbols p ")
		TEXT("JOIN files f ON p.file_id=f.id WHERE p.name=substr(s.qualified_name,1,length(s.qualified_name)-length(s.name)-2) ")
		TEXT("AND p.kind IN ('class','struct') ORDER BY (p.line_end>p.line_start) DESC,p.id LIMIT 1) ")
		TEXT("WHERE s.file_id IN (SELECT id FROM retained) AND parent_symbol_id IS NULL AND s.qualified_name<>s.name;"))) return false;

	FSQLitePreparedStatement Probe, Store, Relink;
	if (!Probe.Create(Sql, TEXT("SELECT probes FROM project_cache WHERE file_id=?;"))
		|| !Store.Create(Sql, TEXT("UPDATE project_cache SET probes=? WHERE file_id=?;"))
		|| !Relink.Create(Sql, TEXT("INSERT INTO relink VALUES(?);"))) return false;
	TArray<const FInput*> Dirty;
	for (const FInput& Input : Inputs)
	{
		if (bShouldStop) return false;
		if (Keep.Contains(Input.Id))
		{
			Probe.Reset();
			Probe.SetBindingValueByIndex(1, Input.Id);
			if (Probe.Step() != EStep::Row) return false;
			FString Lookups;
			Probe.GetColumnValueByIndex(0, Lookups);
			if (!NeedsRelink(Lookups, SymbolNameToId)) continue;
			Relink.Reset();
			Relink.SetBindingValueByIndex(1, Input.Id);
			if (Relink.Step() != EStep::Done) return false;
		}
		Dirty.Add(&Input);
	}
	Probe.Destroy();
	if (Dirty.Num() > Changed && !Sql.Execute(*FString::Printf(
		TEXT("DELETE FROM \"references\" WHERE id>%lld AND file_id IN (SELECT id FROM relink);"), Refs))) return false;

	UE_LOG(LogMonolithSource, Log, TEXT("Project refresh: resolving references for %d files after %.2fs"), Dirty.Num(), FPlatformTime::Seconds() - Start);
	FMonolithReferenceBuilder Builder(DB, SymbolNameToId);
	TMap<FString, int64> Lookups;
	for (const FInput* Input : Dirty)
	{
		if (bShouldStop || Builder.ExtractReferences(Input->Path, Input->Id, &Lookups) < 0 || DB.HasWriteError()) return false;
		FString Digest;
		if (!HashFile(Input->Path, Digest) || Digest != Input->Digest) return false;
		FString Content;
		for (const auto& Pair : Lookups)
			Content += Pair.Key + TEXT("\t") + LexToString(Pair.Value) + TEXT("\n");
		Store.Reset();
		Store.SetBindingValueByIndex(1, Content);
		Store.SetBindingValueByIndex(2, Input->Id);
		if (Store.Step() != EStep::Done) return false;
	}
	DB.SetMeta(TEXT("index_timestamp"), LexToString(FDateTime::UtcNow().ToUnixTimestamp()));
	DB.SetMeta(TEXT("total_files"), FString::FromInt(Inputs.Num()));
	DB.SetMeta(TEXT("total_symbols"), FString::FromInt(RetainedSymbols + TotalSymbolsExtracted.Load()));
	UE_LOG(LogMonolithSource, Log, TEXT("Project refresh: parsed %d, rebuilt references for %d files in %.2fs"),
		Changed, Dirty.Num(), FPlatformTime::Seconds() - Start);
	return true;
}
