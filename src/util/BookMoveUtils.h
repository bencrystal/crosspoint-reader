#pragma once

#include <string>

enum class BookMoveResult { Ok, DestExists, RenameFailed };

// Moves a file into dstDir (created if missing), keeping the filename.
// For EPUBs the /.crosspoint cache dir is renamed too (its name hashes the
// path) so reading progress survives; other formats re-parse after a move,
// an accepted v1 limitation. Recent-books entries are repointed either way.
BookMoveResult moveBookFile(const std::string& srcPath, const char* dstDir);
