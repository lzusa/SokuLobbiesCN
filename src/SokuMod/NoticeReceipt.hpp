#pragma once

#include "NoticeBoard.hpp"
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>

namespace NoticeBoard {
inline std::filesystem::path receiptPath(const std::filesystem::path &folder, const std::string &scope) {
	return folder / "notice-read" / (std::to_string(cacheKey(scope)) + ".txt");
}

inline bool unread(const Notice &notice, const std::filesystem::path &path) {
	if (notice.text.empty()) return false;
	std::ifstream input(path);
	std::string revision;
	int64_t readAt = 0;
	// The first field identifies the exact revision seen at readAt. Client and
	// server clocks can differ, so compare revisions rather than wall clocks.
	return !(input >> std::setw(48) >> revision >> readAt) || readAt <= 0 || revision != notice.revision();
}

inline bool markRead(const Notice &notice, const std::filesystem::path &path) {
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);
	if (ec) return false;
	std::ofstream output(path);
	output << notice.revision() << ' ' << std::time(nullptr) << '\n';
	output.close();
	return !!output;
}
}
