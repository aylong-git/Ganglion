#pragma once
#include <string>

// Resolve a file under AppCore/assets without depending on the process CWD.
// Example: GetAssetPath("head_object.obj")
std::string GetAssetPath(const std::string& relativeUnderAssets);

// Windows: if a lib/ folder sits next to the executable, add it to the DLL
// search path. Safe to call more than once. No-op on macOS.
void ConfigureRuntimeLibrarySearch();

unsigned int LoadComponentTexture(const char* filepath, int* outW = nullptr, int* outH = nullptr);
