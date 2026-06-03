// LocalAIBridge shared helper utilities implementation.

#include "LABUtils.h"
#include "LocalAIBridge.h"

#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "HAL/PlatformFileManager.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

// ---- File I/O ---------------------------------------------------------------

bool FLABUtils::ReadTextFile(const FString& AbsPath, FString& OutContents)
{
	OutContents.Reset();
	if (AbsPath.IsEmpty())
	{
		return false;
	}
	return FFileHelper::LoadFileToString(OutContents, *AbsPath);
}

bool FLABUtils::WriteTextFile(const FString& AbsPath, const FString& Contents)
{
	if (AbsPath.IsEmpty())
	{
		return false;
	}

	// Ensure the parent directory exists.
	const FString Dir = FPaths::GetPath(AbsPath);
	if (!Dir.IsEmpty())
	{
		IPlatformFile& PF = FPlatformFileManager::Get().GetPlatformFile();
		if (!PF.DirectoryExists(*Dir))
		{
			PF.CreateDirectoryTree(*Dir);
		}
	}

	// Atomic-ish write: write to a temp file, then move over the target so a
	// polling reader never observes a half-written response.
	const FString TmpPath = AbsPath + TEXT(".tmp");

	const bool bWrote = FFileHelper::SaveStringToFile(
		Contents,
		*TmpPath,
		FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);

	if (!bWrote)
	{
		UE_LOG(LogLocalAIBridge, Warning, TEXT("WriteTextFile: failed to write temp file '%s'."), *TmpPath);
		return false;
	}

	IPlatformFile& PF = FPlatformFileManager::Get().GetPlatformFile();

	// MoveFile does not overwrite on all platforms; remove the destination first.
	if (PF.FileExists(*AbsPath))
	{
		PF.DeleteFile(*AbsPath);
	}

	if (!PF.MoveFile(*AbsPath, *TmpPath))
	{
		// Fallback: direct write if the move failed for any reason.
		UE_LOG(LogLocalAIBridge, Warning, TEXT("WriteTextFile: MoveFile failed for '%s'; writing directly."), *AbsPath);
		PF.DeleteFile(*TmpPath);
		return FFileHelper::SaveStringToFile(
			Contents,
			*AbsPath,
			FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	}

	return true;
}

bool FLABUtils::DeleteFileIfExists(const FString& AbsPath)
{
	if (AbsPath.IsEmpty())
	{
		return true;
	}

	IPlatformFile& PF = FPlatformFileManager::Get().GetPlatformFile();
	if (!PF.FileExists(*AbsPath))
	{
		return true;
	}
	return PF.DeleteFile(*AbsPath);
}

// ---- JSON -------------------------------------------------------------------

TSharedPtr<FJsonObject> FLABUtils::ParseJsonObject(const FString& JsonText, FString& OutError)
{
	OutError.Reset();

	if (JsonText.IsEmpty())
	{
		OutError = TEXT("Empty JSON payload.");
		return nullptr;
	}

	TSharedPtr<FJsonObject> Obj;
	TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(JsonText);
	if (!FJsonSerializer::Deserialize(Reader, Obj) || !Obj.IsValid())
	{
		OutError = TEXT("Failed to parse JSON object.");
		return nullptr;
	}
	return Obj;
}

FString FLABUtils::SerializeJsonObject(const TSharedRef<FJsonObject>& Obj)
{
	FString Out;
	TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
	FJsonSerializer::Serialize(Obj, Writer);
	Writer->Close();
	return Out;
}

FString FLABUtils::SerializeJsonObject(const TSharedPtr<FJsonObject>& Obj)
{
	if (!Obj.IsValid())
	{
		return FString();
	}
	return SerializeJsonObject(Obj.ToSharedRef());
}

// ---- Path safety ------------------------------------------------------------

FString FLABUtils::ProjectDirAbs()
{
	FString Dir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	FPaths::NormalizeDirectoryName(Dir);
	return Dir;
}

bool FLABUtils::ResolveInsideProject(const FString& InPath, FString& OutAbsPath, FString& OutError)
{
	OutAbsPath.Reset();
	OutError.Reset();

	if (InPath.IsEmpty())
	{
		OutError = TEXT("Empty path.");
		return false;
	}

	const FString ProjectDir = ProjectDirAbs();

	// Resolve: absolute stays as-is; relative is anchored at the project dir.
	FString Candidate = InPath;
	if (FPaths::IsRelative(Candidate))
	{
		Candidate = FPaths::Combine(ProjectDir, Candidate);
	}

	Candidate = FPaths::ConvertRelativePathToFull(Candidate);
	FPaths::NormalizeFilename(Candidate);

	// Reject anything that climbed above the project dir.
	FString NormalizedProject = ProjectDir;
	FPaths::NormalizeDirectoryName(NormalizedProject);

	// Compare on a trailing-slash-normalized prefix so "ProjectDirEvil" is not
	// accepted as being inside "ProjectDir".
	const FString ProjectPrefix = NormalizedProject + TEXT("/");
	const FString CandidateWithSlash = Candidate + TEXT("/");

	if (!Candidate.StartsWith(NormalizedProject, ESearchCase::IgnoreCase) ||
		!CandidateWithSlash.StartsWith(ProjectPrefix, ESearchCase::IgnoreCase))
	{
		OutError = FString::Printf(TEXT("Path '%s' is outside the project directory."), *InPath);
		return false;
	}

	OutAbsPath = Candidate;
	return true;
}

// ---- Math from JSON arrays --------------------------------------------------

namespace
{
	bool ReadNumberArray(const TSharedPtr<FJsonValue>& Value, int32 MinCount, double& A, double& B, double& C)
	{
		if (!Value.IsValid() || Value->Type != EJson::Array)
		{
			return false;
		}

		const TArray<TSharedPtr<FJsonValue>>& Arr = Value->AsArray();
		if (Arr.Num() < MinCount)
		{
			return false;
		}

		// Each element must be numeric.
		for (int32 i = 0; i < MinCount; ++i)
		{
			if (!Arr[i].IsValid() || Arr[i]->Type != EJson::Number)
			{
				return false;
			}
		}

		A = Arr[0]->AsNumber();
		B = Arr[1]->AsNumber();
		C = Arr[2]->AsNumber();
		return true;
	}
}

bool FLABUtils::VectorFromJson(const TSharedPtr<FJsonValue>& Value, FVector& OutVector)
{
	double X, Y, Z;
	if (!ReadNumberArray(Value, 3, X, Y, Z))
	{
		return false;
	}
	OutVector = FVector(X, Y, Z);
	return true;
}

bool FLABUtils::RotatorFromJson(const TSharedPtr<FJsonValue>& Value, FRotator& OutRotator)
{
	double Pitch, Yaw, Roll;
	if (!ReadNumberArray(Value, 3, Pitch, Yaw, Roll))
	{
		return false;
	}
	OutRotator = FRotator(Pitch, Yaw, Roll);
	return true;
}

bool FLABUtils::VectorFromField(const TSharedPtr<FJsonObject>& Obj, const FString& Field, FVector& OutVector)
{
	if (!Obj.IsValid())
	{
		return false;
	}
	const TSharedPtr<FJsonValue> Value = Obj->TryGetField(Field);
	return VectorFromJson(Value, OutVector);
}

bool FLABUtils::RotatorFromField(const TSharedPtr<FJsonObject>& Obj, const FString& Field, FRotator& OutRotator)
{
	if (!Obj.IsValid())
	{
		return false;
	}
	const TSharedPtr<FJsonValue> Value = Obj->TryGetField(Field);
	return RotatorFromJson(Value, OutRotator);
}

// ---- JSON emitters for math types -------------------------------------------

TArray<TSharedPtr<FJsonValue>> FLABUtils::JsonFromVector(const FVector& V)
{
	TArray<TSharedPtr<FJsonValue>> Out;
	Out.Add(MakeShared<FJsonValueNumber>(V.X));
	Out.Add(MakeShared<FJsonValueNumber>(V.Y));
	Out.Add(MakeShared<FJsonValueNumber>(V.Z));
	return Out;
}

TArray<TSharedPtr<FJsonValue>> FLABUtils::JsonFromRotator(const FRotator& R)
{
	TArray<TSharedPtr<FJsonValue>> Out;
	Out.Add(MakeShared<FJsonValueNumber>(R.Pitch));
	Out.Add(MakeShared<FJsonValueNumber>(R.Yaw));
	Out.Add(MakeShared<FJsonValueNumber>(R.Roll));
	return Out;
}
