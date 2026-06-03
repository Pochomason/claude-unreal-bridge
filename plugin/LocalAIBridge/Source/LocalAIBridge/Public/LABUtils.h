// LocalAIBridge shared helper utilities.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * Stateless helper utilities shared by the core loop and the handlers.
 * Everything is static; this struct is just a namespace.
 */
struct LOCALAIBRIDGE_API FLABUtils
{
	// ---- File I/O (UTF-8 text) -------------------------------------------

	/** Read a whole text file as UTF-8. Returns false on failure. */
	static bool ReadTextFile(const FString& AbsPath, FString& OutContents);

	/**
	 * Atomically write a text file as UTF-8 (no BOM).
	 * Writes to "<path>.tmp" then moves into place so readers never see a partial file.
	 */
	static bool WriteTextFile(const FString& AbsPath, const FString& Contents);

	/** Delete a file if it exists. Returns true if it no longer exists afterwards. */
	static bool DeleteFileIfExists(const FString& AbsPath);

	// ---- JSON ------------------------------------------------------------

	/** Parse a JSON object from a string. Returns nullptr (and fills OutError) on failure. */
	static TSharedPtr<FJsonObject> ParseJsonObject(const FString& JsonText, FString& OutError);

	/** Serialize a JSON object to a compact (single-line) string. */
	static FString SerializeJsonObject(const TSharedRef<FJsonObject>& Obj);

	/** Serialize a JSON object to a compact string (shared-ptr overload; empty if null). */
	static FString SerializeJsonObject(const TSharedPtr<FJsonObject>& Obj);

	// ---- Path safety -----------------------------------------------------

	/** Absolute, normalized FPaths::ProjectDir(). */
	static FString ProjectDirAbs();

	/**
	 * Validate that InPath resolves to a location inside the project directory.
	 * Accepts relative (resolved against project dir) or absolute paths.
	 * On success returns true and fills OutAbsPath with the normalized absolute path.
	 * On failure returns false and fills OutError.
	 */
	static bool ResolveInsideProject(const FString& InPath, FString& OutAbsPath, FString& OutError);

	// ---- Math from JSON arrays ------------------------------------------

	/**
	 * Build an FVector from a JSON value expected to be an array [x, y, z].
	 * Returns false if the value is not an array of (at least) 3 numbers.
	 */
	static bool VectorFromJson(const TSharedPtr<FJsonValue>& Value, FVector& OutVector);

	/**
	 * Build an FRotator from a JSON value expected to be an array [pitch, yaw, roll].
	 * Returns false if the value is not an array of (at least) 3 numbers.
	 */
	static bool RotatorFromJson(const TSharedPtr<FJsonValue>& Value, FRotator& OutRotator);

	/** Read a named array field of Obj into an FVector [x, y, z]. */
	static bool VectorFromField(const TSharedPtr<FJsonObject>& Obj, const FString& Field, FVector& OutVector);

	/** Read a named array field of Obj into an FRotator [pitch, yaw, roll]. */
	static bool RotatorFromField(const TSharedPtr<FJsonObject>& Obj, const FString& Field, FRotator& OutRotator);

	// ---- JSON emitters for math types -----------------------------------

	/** Make a JSON array [x, y, z] from a vector. */
	static TArray<TSharedPtr<FJsonValue>> JsonFromVector(const FVector& V);

	/** Make a JSON array [pitch, yaw, roll] from a rotator. */
	static TArray<TSharedPtr<FJsonValue>> JsonFromRotator(const FRotator& R);
};
