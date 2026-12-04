#pragma once
#include <filesystem>
#include <string>

namespace wsm::runtime {
// Select storage before any VM or download exists. Existing data is never moved or deleted.
bool select_runtime_storage(const std::filesystem::path& root,
                            const std::filesystem::path& destination, std::string& error);
std::filesystem::path runtime_storage_path(const std::filesystem::path& root);
// Detects and removes dangling NTFS junctions created by select_runtime_storage() when the
// external runtime folder was deleted or detached, and clears orphaned config pointers so
// wsmd can start cleanly. Healthy junctions are never modified.
bool repair_broken_runtime_storage(const std::filesystem::path& root, std::string* report = nullptr);
}
