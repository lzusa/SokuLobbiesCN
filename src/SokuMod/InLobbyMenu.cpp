//
// Created by PinkySmile on 02/10/2022.
//

#define _USE_MATH_DEFINES
#include <dinput.h>
#include <filesystem>
#include <random>
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <cwctype>
#include <array>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include "InLobbyMenu.hpp"
#include "HostPublicationPolicy.hpp"
#include "ClientChatLog.hpp"
#include "LobbyData.hpp"
#include "data.hpp"
#include "SmallHostlist.hpp"
#include "SpectatorMatch.hpp"
#include "encodingConverter.hpp"
#include "createUTFTexture.hpp"
#include "integration.hpp"
#include "getPublicIp.hpp"
#include "ipv6map_extern.hpp"
#include "Blocklist.hpp"
#include "IniConfig.hpp"
#include "InputBox.hpp"
#include "Utf8Name.hpp"
#include "ClientPerformance.hpp"
#include "NearbyRatingCards.hpp"
#include "NoticeReceipt.hpp"
#include "OptionsMenu.hpp"
#include "LobbyNetwork.hpp"
#include "OpponentChat.hpp"

#define CHAT_CHARACTER_LIMIT 512
#define BOX_TEXTURE_SIZE {0x2000, 30}
#define TEXTURE_MAX_SIZE 344
#define CURSOR_ENDX 637
#define CURSOR_STARTX 293
#define CURSOR_STARTY 184
#define MAX_LINE_SIZE 342
#define SCROLL_AMOUNT 20
#define CHAT_FONT_HEIGHT 14
#define ELEVEATOR_CTR_DIVIDER 90.f
#define EMOTE_PICKER_COLUMNS 8
#define EMOTE_PICKER_ROWS 4
#define EMOTE_PICKER_PAGE_SIZE (EMOTE_PICKER_COLUMNS * EMOTE_PICKER_ROWS)

static constexpr auto TEXT_BUBBLE_LIFETIME = std::chrono::milliseconds(10000);
static constexpr auto SPECTATOR_CONNECT_TIMEOUT = std::chrono::seconds(6);

static long long spectatorClockMilliseconds()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()
	).count();
}

#define DEBUG_COLOR 0x404040

struct CDesignSprite {
	void *vftable; // =008576ac
	float UNKNOWN_1[2];
	float x;
	float y;
	uint8_t active;
	uint8_t UNKNOWN_2[3];
	int32_t UNKNOWN_3;
};

auto &messageBox = *(CDesignSprite**)0x89a390;
InLobbyMenu *activeMenu = nullptr;
static WNDPROC Original_WndProc = nullptr;
static std::mutex ptrMutex;
static std::mt19937 random;

namespace {
float gameSeGain()
{
    // TH123 1.10a: the SE setter (0x0043E230) writes the linear gain
    // to the SE manager (0x0089F9F8 + 0x450). VolumeChanger calls this setter too.
    constexpr std::uintptr_t seGainAddress = 0x0089FE48;
    const float gain = *reinterpret_cast<const volatile float *>(seGainAddress);
    return gain >= 0.f && gain <= 1.f ? gain : 0.f;
}
	std::wstring ratingCharacterName(const std::string &code) {
		static const std::map<std::string, std::wstring> names = {
			{"reimu", L"灵梦"}, {"marisa", L"魔理沙"}, {"sakuya", L"咲夜"}, {"alice", L"爱丽丝"},
			{"patchouli", L"帕秋莉"}, {"youmu", L"妖梦"}, {"remilia", L"蕾米"}, {"yuyuko", L"幽幽子"},
			{"yukari", L"紫"}, {"suika", L"萃香"}, {"reisen", L"铃仙"}, {"aya", L"文"}, {"komachi", L"小町"},
			{"iku", L"衣玖"}, {"tenshi", L"天子"}, {"sanae", L"早苗"}, {"cirno", L"琪露诺"},
			{"meiling", L"美铃"}, {"utsuho", L"空"}, {"suwako", L"诹访子"}
		};
		const auto found = names.find(code);
		if (found != names.end()) return found->second;
		return convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(code);
	}
	void transferLobbyTexture(SokuLib::DrawUtils::Texture &from, SokuLib::DrawUtils::Texture &to) {
		if (!from.hasTexture()) return;
		const auto size = from.getSize();
		to.setHandle(from.releaseHandle(), size);
	}
	// Log slow preparation only; never include player names or chat contents.
	struct LobbyPreparationTimer {
		const char *label;
		std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		~LobbyPreparationTimer() noexcept {
#ifdef SOKU_CLIENT_PERFORMANCE
			// The diagnostic build uses the asynchronous aggregate logger instead.
			return;
#endif
			try {
				const auto elapsed = std::chrono::steady_clock::now() - started;
				if (elapsed < std::chrono::milliseconds(4)) return;
				static auto lastLog = std::chrono::steady_clock::time_point{};
				const auto now = std::chrono::steady_clock::now();
				if (now - lastLog < std::chrono::seconds(1)) return;
				lastLog = now;
				const auto path = std::filesystem::path(profileFolderPath) / "lobby-performance.log";
				std::error_code ec;
				const auto bytes = std::filesystem::file_size(path, ec);
				if (FILE *file = _wfopen(path.c_str(), !ec && bytes > 1024 * 1024 ? L"w" : L"a")) {
					fprintf(file, "tick=%llu %s elapsed_us=%lld\n", GetTickCount64(), label,
						static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
					fclose(file);
				}
			} catch (...) {}
		}
	};
}

struct RecentOpponentSession {
	uint32_t playerId;
	std::string playerName;
	uint32_t machineId;
	bool matchActive;
	std::chrono::steady_clock::time_point expiresAt;
	std::string lobbyIdentity;
};

static std::optional<RecentOpponentSession> recentOpponentSession;
static std::mutex recentOpponentSessionMutex;

struct RecentPlayerSelectionsSession {
	std::deque<std::pair<uint32_t, std::string>> selections;
	std::string lobbyIdentity;
};

static std::optional<RecentPlayerSelectionsSession> recentPlayerSelectionsSession;
static std::mutex recentPlayerSelectionsSessionMutex;

static void replaceAll(std::string &value, const std::string &from, const std::string &to)
{
	if (from.empty())
		return;
	for (size_t pos = 0; (pos = value.find(from, pos)) != std::string::npos; pos += to.size())
		value.replace(pos, from.size(), to);
}

static std::string localizeKickReason(const std::string &reason)
{
	if (reason == "Timed out")
		return "连接超时。";
	if (reason == "Socket error")
		return "网络连接错误。";
	if (reason == "Server is full")
		return "服务器人数已满。";
	if (reason == "Server closed")
		return "服务器已关闭。";
	if (reason == "Incorrect password")
		return "密码错误。";
	if (reason == "Outdated server!")
		return "服务器版本过旧。";
	if (reason == "You are running an old version of SokuLobbies! Please update your mod and try again.")
		return "你的 SokuLobbies 版本过旧，请更新模组后重试。";
	constexpr char inactivePrefix[] = "Kicked for being inactive for ";
	constexpr char inactiveSuffix[] = " minutes.";
	if (
		reason.size() > sizeof(inactivePrefix) - 1 + sizeof(inactiveSuffix) - 1 &&
		reason.compare(0, sizeof(inactivePrefix) - 1, inactivePrefix) == 0 &&
		reason.compare(reason.size() - (sizeof(inactiveSuffix) - 1), sizeof(inactiveSuffix) - 1, inactiveSuffix) == 0
	)
		return "因持续 " + reason.substr(
			sizeof(inactivePrefix) - 1,
			reason.size() - (sizeof(inactivePrefix) - 1) - (sizeof(inactiveSuffix) - 1)
		) + " 分钟不活跃而被踢出。";
	constexpr char bannedPrefix[] = "You are banned from this server: ";
	if (reason.compare(0, sizeof(bannedPrefix) - 1, bannedPrefix) == 0)
		return "你已被此服务器封禁：" + reason.substr(sizeof(bannedPrefix) - 1);
	constexpr char invalidNamePrefix[] = "Invalid name (contains ";
	if (reason.compare(0, sizeof(invalidNamePrefix) - 1, invalidNamePrefix) == 0)
		return "玩家名称无效（包含 " + reason.substr(sizeof(invalidNamePrefix) - 1);
	constexpr char protocolPrefix[] = "Protocol error: ";
	if (reason.compare(0, sizeof(protocolPrefix) - 1, protocolPrefix) == 0)
		return "协议错误：" + reason.substr(sizeof(protocolPrefix) - 1);
	constexpr char internalPrefix[] = "Internal server error: ";
	if (reason.compare(0, sizeof(internalPrefix) - 1, internalPrefix) == 0)
		return "服务器内部错误：" + reason.substr(sizeof(internalPrefix) - 1);
	return reason;
}

static std::string localizeLobbyMessage(const std::string &message)
{
	// Older block-aware servers use this compatibility response for clients
	// rejected by the machine owner. It is specific to blacklist rejection.
	if (
		message == "Unable to join this arcade machine." ||
		message == "无法加入该对战机。\nUnable to join this arcade machine."
	)
		return chineseLanguage ? "你已被该玩家拉黑。" : "You have been blacklisted by this player.";
	if (!chineseLanguage)
		return message;
	constexpr char publicIpErrorPrefix[] = "Failed to get public IP";
	if (message.compare(0, sizeof(publicIpErrorPrefix) - 1, publicIpErrorPrefix) == 0)
		return "无法获取IP地址，请使用swarm的IP用于大厅";
	if (message == "Connection closed")
		return "与服务器的连接已关闭。";
	if (message == "Failed to join lobby: Connection timed out.")
		return "进入大厅失败：连接超时。";
	if (message == "You have been blacklisted by this player.")
		return "你已被该玩家拉黑。";
	if (message == "This player is in your blacklist.")
		return "该玩家已在你的黑名单中。";
	constexpr char joinedSuffix[] = " has joined the lobby.";
	constexpr char disconnectedSuffix[] = " has disconnected";
	constexpr char kickedMarker[] = " has been kicked: ";
	if (message.size() >= sizeof(joinedSuffix) - 1 && message.compare(message.size() - (sizeof(joinedSuffix) - 1), sizeof(joinedSuffix) - 1, joinedSuffix) == 0)
		return message.substr(0, message.size() - (sizeof(joinedSuffix) - 1)) + " 已进入大厅。";
	if (message.size() >= sizeof(disconnectedSuffix) - 1 && message.compare(message.size() - (sizeof(disconnectedSuffix) - 1), sizeof(disconnectedSuffix) - 1, disconnectedSuffix) == 0)
		return message.substr(0, message.size() - (sizeof(disconnectedSuffix) - 1)) + " 已断开连接。";
	auto kicked = message.find(kickedMarker);
	if (kicked != std::string::npos)
		return message.substr(0, kicked) + " 已被踢出：" + localizeKickReason(message.substr(kicked + sizeof(kickedMarker) - 1));
	constexpr char joinedArcadePrefix[] = "You joined arcade ";
	if (message.compare(0, sizeof(joinedArcadePrefix) - 1, joinedArcadePrefix) == 0)
		return "你已进入对战机 " + message.substr(sizeof(joinedArcadePrefix) - 1);
	constexpr char leftArcadePrefix[] = "You left arcade ";
	if (message.compare(0, sizeof(leftArcadePrefix) - 1, leftArcadePrefix) == 0)
		return "你已离开对战机 " + message.substr(sizeof(leftArcadePrefix) - 1);
	constexpr char kickedPrefix[] = "Kicked: ";
	if (message.compare(0, sizeof(kickedPrefix) - 1, kickedPrefix) == 0)
		return "已被踢出：" + localizeKickReason(message.substr(sizeof(kickedPrefix) - 1));

	std::string localized = message;
	replaceAll(localized, "Cannot join arcade ", "无法进入对战机 ");
	replaceAll(localized, " because the players here are using a different netplay version than you.", "：其中玩家使用的联机版本与你不同。");
	replaceAll(localized, " because your Soku2 version mismatches.", "：双方的 Soku2 版本不一致。");
	replaceAll(localized, "Your version: ", "你的版本：");
	replaceAll(localized, "Their version: ", "对方版本：");
	replaceAll(localized, "Unknown version string.", "未知版本。");
	replaceAll(localized, " without SWR.", "，未启用 SWR。");
	replaceAll(localized, " with SWR.", "，启用 SWR。");
	replaceAll(localized, "Not found.", "未检测到。");
	return localized;
}

static std::wstring messageBoxText(const std::string &text)
{
	try {
		return convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(text);
	} catch (...) {
		if (text.empty())
			return {};
		int size = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
		if (size <= 0)
			return std::wstring(text.begin(), text.end());
		std::wstring result(size, L'\0');
		MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
		return result;
	}
}

static bool isRectVisible(int x, int y, int width, int height, int margin = 0)
{
	return x + width >= -margin && y + height >= -margin && x <= 640 + margin && y <= 480 + margin;
}

static void drawUnreadNoticeRim(SokuLib::DrawUtils::Sprite &sprite, int x, int y, int radius)
{
	// Keep the board's texture alpha, but draw a solid silhouette behind it.
	auto *device = SokuLib::pd3dDev;
	DWORD colorOp, colorArg;
	if (FAILED(device->GetTextureStageState(0, D3DTSS_COLOROP, &colorOp)) ||
		FAILED(device->GetTextureStageState(0, D3DTSS_COLORARG2, &colorArg)))
		return;
	const auto tint = sprite.tint;
	device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	sprite.tint = SokuLib::Color{255, 83, 31, 255};
	for (int dy : {-radius, 0, radius})
		for (int dx : {-radius, 0, radius}) {
			if (!dx && !dy) continue;
			sprite.setPosition({x + dx, y + dy});
			sprite.draw();
		}
	sprite.tint = tint;
	device->SetTextureStageState(0, D3DTSS_COLOROP, colorOp);
	device->SetTextureStageState(0, D3DTSS_COLORARG2, colorArg);
}

static bool naturalAliasLess(const std::string &left, const std::string &right)
{
	size_t leftPos = 0;
	size_t rightPos = 0;

	while (leftPos < left.size() && rightPos < right.size()) {
		auto leftChar = static_cast<unsigned char>(left[leftPos]);
		auto rightChar = static_cast<unsigned char>(right[rightPos]);
		if (std::isdigit(leftChar) && std::isdigit(rightChar)) {
			auto leftEnd = leftPos;
			auto rightEnd = rightPos;

			while (leftEnd < left.size() && std::isdigit(static_cast<unsigned char>(left[leftEnd])))
				leftEnd++;
			while (rightEnd < right.size() && std::isdigit(static_cast<unsigned char>(right[rightEnd])))
				rightEnd++;
			auto leftNumber = leftPos;
			auto rightNumber = rightPos;
			while (leftNumber < leftEnd && left[leftNumber] == '0')
				leftNumber++;
			while (rightNumber < rightEnd && right[rightNumber] == '0')
				rightNumber++;
			auto leftDigits = leftEnd - leftNumber;
			auto rightDigits = rightEnd - rightNumber;

			if (leftDigits != rightDigits)
				return leftDigits < rightDigits;
			for (size_t i = 0; i < leftDigits; i++)
				if (left[leftNumber + i] != right[rightNumber + i])
					return left[leftNumber + i] < right[rightNumber + i];
			if (leftEnd - leftPos != rightEnd - rightPos)
				return leftEnd - leftPos < rightEnd - rightPos;
			leftPos = leftEnd;
			rightPos = rightEnd;
			continue;
		}
		auto foldedLeft = static_cast<unsigned char>(std::tolower(leftChar));
		auto foldedRight = static_cast<unsigned char>(std::tolower(rightChar));

		if (foldedLeft != foldedRight)
			return foldedLeft < foldedRight;
		leftPos++;
		rightPos++;
	}
	return left.size() < right.size();
}

static std::optional<LRESULT> handleLobbyWindowMessage(const HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	if (
		uMsg == WM_IME_NOTIFY &&
		wParam == IMN_PRIVATE && (
			lParam == 1 || lParam == 2 ||
			lParam == 16|| lParam == 17||
			lParam == 26|| lParam == 27|| lParam == 28
		)
	)
		return 0;

	unsigned eventList[] = {
		WM_IME_STARTCOMPOSITION,
		WM_IME_ENDCOMPOSITION,
		WM_INPUTLANGCHANGE,
		WM_IME_COMPOSITION,
		WM_IME_NOTIFY,
		WM_KEYDOWN,
		WM_KEYUP,
		WM_KILLFOCUS
	};
	const size_t size = sizeof(eventList) / sizeof(*eventList);

	if (std::find(eventList, eventList + size, uMsg) == eventList + size)
		return std::nullopt;
	if (uMsg == WM_IME_NOTIFY) {
		if (wParam == IMN_SETCONVERSIONMODE) {
			std::lock_guard<std::mutex> pointerLock(ptrMutex);
			if (!activeMenu) {
				return std::nullopt;
			}
			if (activeMenu->immCtx)
				ImmReleaseContext(hWnd, activeMenu->immCtx);
			activeMenu->immCtx = nullptr;
			activeMenu->immComposition.clear();
			activeMenu->compositionCursor = 0;
		} else if (wineVersion && (wParam == 0xf || wParam == 0x10))
			//#define IMN_WINE_SET_OPEN_STATUS  0x000f
			//#define IMN_WINE_SET_COMP_STRING  0x0010
			// On wine>=8.9 IMN_WINE_SET_COMP_STRING should be processed by DefWindowProc,
			// or all other WM_IME_* messages will not be got.
			// But th123 doesn't call DefWindowProc when processing WM_IME_NOTIFY.
			return DefWindowProc(hWnd, uMsg, wParam, lParam);

		return std::nullopt;
	}
	std::lock_guard<std::mutex> pointerLock(ptrMutex);
	if (!activeMenu) {
		return std::nullopt;
	}
	if (uMsg == WM_KILLFOCUS) {
		activeMenu->onInputFocusLost();
	} else if (uMsg == WM_INPUTLANGCHANGE) {
		activeMenu->immComposition.clear();
	} else if (uMsg == WM_IME_STARTCOMPOSITION) {
		activeMenu->immCtx = ImmGetContext(SokuLib::window);
		// This disables the windows builtin IME window.
		// For now we keep it because part of its features are not properly supported.
		//ptrMutex.unlock();
		//return 0;
	} else if (uMsg == WM_IME_ENDCOMPOSITION) {
		MSG compositionMsg;

		if (
			::PeekMessage(&compositionMsg, hWnd, WM_IME_STARTCOMPOSITION, WM_IME_COMPOSITION, PM_NOREMOVE) &&
			compositionMsg.message == WM_IME_COMPOSITION &&
			(compositionMsg.lParam & GCS_RESULTSTR)
		) {
			return std::nullopt;
		}
		if (activeMenu->immCtx)
			ImmReleaseContext(hWnd, activeMenu->immCtx);
		activeMenu->immCtx = nullptr;
		activeMenu->immComposition.clear();
		activeMenu->compositionCursor = 0;
		// This disables the windows builtin IME window.
		// For now we keep it because part of its features are not properly supported.
		//ptrMutex.unlock();
		//return 0;
	} else if (uMsg == WM_IME_COMPOSITION) {
		// Wine (>=8.9, <=8.14) doesn't send WM_IME_STARTCOMPOSITION and WM_IME_ENDCOMPOSITION,
		// so here we call ImmGetContext as a workaround if necessary.
		// Moreover, ImmReleaseContext on Wine does nothing but returns true.
		// As a result, the possible absence of WM_IME_ENDCOMPOSITION on Wine doesn't matter.
		if (wineVersion && activeMenu->immCtx == nullptr)
			activeMenu->wineWorkaroundNeeded = true;
		if (activeMenu->wineWorkaroundNeeded)
			activeMenu->immCtx = ImmGetContext(hWnd);
		if (!activeMenu->immCtx)
			activeMenu->immCtx = ImmGetContext(hWnd);
		if (!activeMenu->immCtx) {
			return std::nullopt;
		}

		activeMenu->onKeyReleased();
		if (lParam & GCS_RESULTSTR) {
			LONG required = ImmGetCompositionStringW(activeMenu->immCtx, GCS_RESULTSTR, nullptr, 0);

			if (required > 0 && required % sizeof(wchar_t) == 0) {
				std::vector<wchar_t> result(required / sizeof(wchar_t));
				LONG copied = ImmGetCompositionStringW(activeMenu->immCtx, GCS_RESULTSTR, result.data(), required);

				if (copied > 0 && copied <= required && copied % sizeof(wchar_t) == 0)
					activeMenu->addString(result.data(), copied / sizeof(wchar_t));
			}
			activeMenu->immComposition.clear();
			activeMenu->textChanged |= 3;
		}
		//required = ImmGetCompositionStringW(activeMenu->immCtx, GCS_COMPATTR, nullptr, 0);
		//printf("GCS_COMPATTR: Required %li\n", required);
		if (lParam & GCS_COMPSTR) {
			LONG required = ImmGetCompositionStringW(activeMenu->immCtx, GCS_COMPSTR, nullptr, 0);

			activeMenu->immComposition.clear();
			if (required > 0 && required % sizeof(wchar_t) == 0) {
				activeMenu->immComposition.resize(required / sizeof(wchar_t));
				LONG copied = ImmGetCompositionStringW(
					activeMenu->immCtx,
					GCS_COMPSTR,
					activeMenu->immComposition.data(),
					required
				);
				if (copied < 0 || copied > required || copied % sizeof(wchar_t) != 0)
					activeMenu->immComposition.clear();
				else
					activeMenu->immComposition.resize(copied / sizeof(wchar_t));
			}
			activeMenu->textChanged |= 2;
		}
		if (lParam & GCS_CURSORPOS) {
			LONG cursor = ImmGetCompositionStringW(
				activeMenu->immCtx,
				GCS_CURSORPOS,
				nullptr,
				0
			);
			activeMenu->compositionCursor = cursor < 0 ? 0 : cursor;
			activeMenu->textChanged |= 4;
		}
	} else if (uMsg == WM_KEYDOWN) {
		activeMenu->onWindowKeyEvent(
			static_cast<unsigned>(wParam),
			true,
			(lParam & (1u << 30)) != 0
		);
		if (wParam == VK_F1 || wParam == VK_F2) return 0;
		BYTE keyboardState[256];
		GetKeyboardState(keyboardState);
		activeMenu->keyBufferUsed = ToUnicode(
			static_cast<UINT>(wParam),
			static_cast<UINT>((lParam >> 16) & 0xFF),
			keyboardState,
			activeMenu->keyBuffer,
			2,
			0
		);

		if (activeMenu->keyBufferUsed > 0) {
			auto decoded = UTF16Decode(std::wstring(activeMenu->keyBuffer, activeMenu->keyBuffer + activeMenu->keyBufferUsed));

			if (!decoded.empty())
				activeMenu->onKeyPressed(decoded[0]);
		}
		if (
			wParam < sizeof(activeMenu->keysPressed) / sizeof(*activeMenu->keysPressed) &&
			wParam != VK_ESCAPE && wParam != VK_F1 &&
			(!activeMenu->isShortcutPanelOpen() || (lParam & (1u << 30)) == 0)
		) {
			std::lock_guard<std::mutex> lock_(activeMenu->keyTimersMutex);
			activeMenu->keysPressed[wParam] = true;
		}
	} else if (uMsg == WM_KEYUP) {
		activeMenu->onWindowKeyEvent(static_cast<unsigned>(wParam), false, false);
		activeMenu->onKeyReleased();
	}
	return std::nullopt;
}

static LRESULT __stdcall Hooked_WndProc(const HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	auto result = runClientWindowCallback("lobby input", [&] { return handleLobbyWindowMessage(hWnd, uMsg, wParam, lParam); });
	if (result) return *result;
	return Original_WndProc ? CallWindowProc(Original_WndProc, hWnd, uMsg, wParam, lParam)
		: DefWindowProc(hWnd, uMsg, wParam, lParam);
}

bool isNumber(const std::string &str)
{
	for (auto c : str)
		if (!std::isdigit(c))
			return false;
	return true;
}

std::vector<std::string> split(const std::string &str, char delim)
{
	auto i = 0;
	std::vector<std::string> list;
	auto pos = str.find(delim);

	while (pos != std::string::npos) {
		list.push_back(str.substr(i, pos - i));
		i = ++pos;
		pos = str.find(delim, pos);
	}
	list.push_back(str.substr(i, str.length()));
	return list;
}

bool checkIp(const std::string &ip)
{
	std::vector<std::string> list = split(ip, '.');

	if (list.size() != 4)
		return false;
	for (const auto &str : list)
		if (!isNumber(str) || stoi(str) > 255 || stoi(str) < 0)
			return false;
	return true;
}

static ClientReconnect::Scene reconnectScene()
{
	using Scene = ClientReconnect::Scene;
	switch (SokuLib::sceneId) {
	case SokuLib::SCENE_SELECTCL: case SokuLib::SCENE_SELECTSV:
	case SokuLib::SCENE_LOADINGCL: case SokuLib::SCENE_LOADINGSV:
	case SokuLib::SCENE_BATTLECL: case SokuLib::SCENE_BATTLESV:
		return Scene::Player;
	case SokuLib::SCENE_LOADINGWATCH: case SokuLib::SCENE_BATTLEWATCH:
		return Scene::Watch;
	case SokuLib::SCENE_TITLE:
		return SokuLib::newSceneId == SokuLib::SCENE_TITLE ? Scene::Lobby : Scene::Other;
	default: return Scene::Other;
	}
}

void InLobbyMenu::_openMessageBox(int sound, const std::string &text, const std::string &title, UINT type)
{
	auto wideText = messageBoxText(text);
	auto wideTitle = messageBoxText(title);
	if (reconnectScene() != ClientReconnect::Scene::Lobby) {
		std::lock_guard<std::mutex> messageBoxMutexGuard(this->_messageBoxQueueMutex);
		this->_messageBoxQueue.push(MessageBoxArgs{sound, std::move(wideText), std::move(wideTitle), type});
	}
	else {
		playSound(sound);
		MessageBoxW(SokuLib::window, wideText.c_str(), wideTitle.c_str(), type);
	}
}

InLobbyMenu::InLobbyMenu(LobbyMenu *menu, SokuLib::MenuConnect *parent, const std::shared_ptr<Connection> &connection) :
	_connection(connection),
	_parent(parent),
	_menu(menu)
{
	LobbyPreparationTimer preparationTimer{"lobby-constructor"};
    _rooftopFireworksEnabled=GetPrivateProfileIntW(L"RooftopFireworks",L"Enabled",1,profilePath)!=0;
    _rooftopSoundEnabled=GetPrivateProfileIntW(L"RooftopFireworks",L"SoundEnabled",1,profilePath)!=0;

	ClientConstructionGuard rollback([this]() noexcept {
		_hostRegistrations.stop();
		_disconnected = true;
		_messageBoxStop = true;
		_finishShutdown();
	});
	SokuLib::FontDescription desc;
	bool hasEnglishPatch = (*(int *)0x411c64 == 1);

	desc.r1 = 255;
	desc.r2 = 255;
	desc.g1 = 255;
	desc.g2 = 255;
	desc.b1 = 255;
	desc.b2 = 255;
	desc.height = CHAT_FONT_HEIGHT + hasEnglishPatch * 2;
	desc.weight = FW_NORMAL;
	desc.italic = 0;
	desc.shadow = 1;
	desc.bufferSize = 1000000;
	desc.charSpaceX = 0;
	desc.charSpaceY = hasEnglishPatch * -2;
	desc.offsetX = 0;
	desc.offsetY = 0;
	desc.useOffset = 0;
	strcpy(desc.faceName, "Tahoma");
	desc.weight = FW_REGULAR;


	this->_chatFont.create();
	this->_chatFont.setIndirect(desc);
	desc.height = 16 + hasEnglishPatch * 2;
	desc.weight = FW_MEDIUM;
	desc.shadow = 0;
	this->_textBubbleFont.create();
	this->_textBubbleFont.setIndirect(desc);
	this->_initEmotePickerOrder();
	for (unsigned i = 0; i < 3; ++i)
		transferLobbyTexture(lobbyData->lobbyMenuTextureCache[i], this->_battleStatus[i].texture);
	transferLobbyTexture(lobbyData->lobbyMenuTextureCache[3], this->_chatSeat.texture);
	transferLobbyTexture(lobbyData->lobbyMenuTextureCache[4], this->_messageBox.texture);
	transferLobbyTexture(lobbyData->lobbyMenuTextureCache[5], this->_loadingGear.texture);

	for (int i = 0; i < 3; i++) {
		const char *paths[3] = {
			"assets/lobby/waiting.png",
			"assets/lobby/fighting.png",
			"assets/lobby/watching.png",
		};

		if (!this->_battleStatus[i].texture.hasTexture())
			this->_battleStatus[i].texture.loadFromFile((std::filesystem::path(profileFolderPath) / paths[i]).string().c_str());
		this->_battleStatus[i].setSize({
			this->_battleStatus[i].texture.getSize().x,
			this->_battleStatus[i].texture.getSize().y
		});
		this->_battleStatus[i].rect.width = this->_battleStatus[i].texture.getSize().x;
		this->_battleStatus[i].rect.height = this->_battleStatus[i].texture.getSize().y;
		this->_battleStatus[i].setPosition({174, 218});
	}

	if (!_board.image.texture.hasTexture()) {
		const auto path = std::filesystem::path(profileFolderPath) / "assets/notice-board.png";
		if (std::filesystem::exists(path)) {
			_board.image.texture.loadFromFile(path.string().c_str());
			const auto size = _board.image.texture.getSize();
			_board.image.rect = {0, 0, static_cast<int>(size.x), static_cast<int>(size.y)};
		}
	}
	if (!this->_chatSeat.texture.hasTexture())
		this->_chatSeat.texture.loadFromFile((std::filesystem::path(profileFolderPath) / "assets/lobby/chat_seat.png").string().c_str());
	this->_chatSeat.setSize({
		this->_chatSeat.texture.getSize().x,
		this->_chatSeat.texture.getSize().y
	});
	this->_chatSeat.rect.width = this->_chatSeat.texture.getSize().x;
	this->_chatSeat.rect.height = this->_chatSeat.texture.getSize().y;
	this->_chatSeat.setPosition({290, 0});
	this->_chatSeat.tint = SokuLib::Color{0xFF, 0xFF, 0xFF, 0};

	this->_loadingText.texture.createFromText("Joining Lobby...", lobbyData->getFont(16), {300, 74});
	this->_loadingText.setSize({
		this->_loadingText.texture.getSize().x,
		this->_loadingText.texture.getSize().y
	});
	this->_loadingText.rect.width = this->_loadingText.texture.getSize().x;
	this->_loadingText.rect.height = this->_loadingText.texture.getSize().y;
	this->_loadingText.setPosition({174, 218});

	if (!this->_messageBox.texture.hasTexture())
		this->_messageBox.texture.loadFromGame("data/menu/21_Base.cv2");
	this->_messageBox.setSize({
		this->_messageBox.texture.getSize().x,
		this->_messageBox.texture.getSize().y
	});
	this->_messageBox.rect.width = this->_messageBox.texture.getSize().x;
	this->_messageBox.rect.height = this->_messageBox.texture.getSize().y;
	this->_messageBox.setPosition({155, 203});

	if (!this->_loadingGear.texture.hasTexture())
		this->_loadingGear.texture.loadFromGame("data/scene/logo/gear.bmp");
	this->_loadingGear.setSize({
		this->_loadingGear.texture.getSize().x,
		this->_loadingGear.texture.getSize().y
	});
	this->_loadingGear.rect.width = this->_loadingGear.texture.getSize().x;
	this->_loadingGear.rect.height = this->_loadingGear.texture.getSize().y;

	this->_textCursor.setSize({1, 14});
	this->_textCursor.setPosition({CURSOR_STARTX, CURSOR_STARTY});
	this->_textCursor.setFillColor(SokuLib::Color::White);
	this->_textCursor.setBorderColor(SokuLib::Color::Transparent);

	this->_textSprite[0].rect.width = CURSOR_ENDX - CURSOR_STARTX;
	this->_textSprite[0].rect.height = 18;
	this->_textSprite[0].setSize(SokuLib::Vector2i{
		this->_textSprite[0].rect.width,
		this->_textSprite[0].rect.height
	}.to<unsigned>());
	this->_textSprite[0].setPosition({CURSOR_STARTX - (*(int *)0x411c64 == 1) * 2, CURSOR_STARTY});
	std::lock_guard<std::mutex> functionMutexGuard(this->_connection->functionMutex);
	this->onConnectRequest = this->_connection->onConnectRequest;
	this->onError = this->_connection->onError;
	this->onImpMsg = this->_connection->onImpMsg;
	this->onMsg = this->_connection->onMsg;
	this->onHostRequest = this->_connection->onHostRequest;
	this->onConnect = this->_connection->onConnect;
	this->onPlayerJoin = this->_connection->onPlayerJoin;
	this->onPlayerLeave = this->_connection->onPlayerLeave;
	this->onDisconnect = this->_connection->onDisconnect;
	this->onArcadeEngage = this->_connection->onArcadeEngage;
	this->onArcadeLeave = this->_connection->onArcadeLeave;
	this->_callbacksInstalled = true;
	this->_connection->onDisconnect = [this]{
		_hostRegistrations.cancel();
		_shortcuts.visible = _editingText = _emotePickerOpen = _quickMessageMenuOpen = false;
		if (_reconnect.waiting) {
			_sessionCleanupPending = true;
			return;
		}
		this->_disconnected = true;
	};
	this->_connection->onPlayerJoin = [this](const Player &r){
		{
			std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
			if (this->_recentOpponent && !this->_recentOpponent->matchActive && this->_recentOpponent->playerName == r.name)
				this->_recentOpponent->playerId = r.id;
		}
		this->_queuePlayerName(r.id, r.name);
	};
	this->_connection->onPlayerLeave = [this](const Player &r){
		if (auto machine = _arcadeMembership.machineOf(r.id)) {
			_arcadeMembership.leave(r.id, *machine);
			_refreshMachineOccupancy(*machine);
		}
		{
			std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
			if (this->_chatOpponent && this->_chatOpponent->id == r.id)
				this->_chatOpponent.reset(); // The server can reuse an ID, even with the same name.
			if (this->_recentOpponent && this->_recentOpponent->playerName == r.name) {
				this->_recentOpponent->matchActive = false;
				this->_recentOpponent->expiresAt = std::chrono::steady_clock::now() + std::chrono::minutes(5);
			}
		}
		this->_saveRecentOpponent();
		this->_queuePlayerRemoval(r.id);
	};
	this->_connection->onConnect = [this](const Lobbies::PacketOlleh &r){
		const bool rejoined = _reconnect.attempts != 0;
		_reconnect.connected(ClientReconnect::Clock::now());
		const auto scene = reconnectScene();
		const auto status = ClientReconnect::status(scene);
		const bool resumeGame = rejoined && status != Lobbies::BATTLE_STATUS_IDLE;
		if (resumeGame) {
			// Restore presence only. Do not claim a seat, publish host info,
			// or invoke any native game-connection callbacks.
			_resumeNeedsLobbyReset = true;
			auto me = _connection->getMe();
			me->battleStatus = status;
			_connection->setSpectatingScene(status == Lobbies::BATTLE_STATUS_SPECTATING);
			Lobbies::PacketBattleStatusUpdate update{0, status};
			_connection->send(&update, sizeof(update));
			_updateNetworkSignal();
		}
		auto &bg = lobbyData->backgrounds[r.bg];
		auto &arcades = lobbyData->arcadesFor(r.bg);
		int id = 0;

		this->_machines.reserve(bg.arcades.size());
		for (auto &arcade : bg.arcades) {
			if (arcade.old)
				this->_machines.emplace_back(
					UINT32_MAX,
					arcade.pos,
					&arcades.hostlist,
					arcades.skins[0]
				);
			else
				this->_machines.emplace_back(
					id,
					arcade.pos,
					&arcades.intro,
					arcades.skins[1]
				);
			id++;
		}
		id = 0;
		this->_elevators.reserve(bg.elevators.size());
		for (auto &elevator : bg.elevators)
			this->_elevators.emplace_back(
				id++,
				elevator.pos,
				elevator,
				lobbyData->elevators[elevator.skin]
			);
		this->_background = r.bg;
		_board.available = bg.mansionV2;
		_board.pos = {bg.startX - 164, bg.platforms[bg.startPlatform].pos.y};
		_board.receipt = NoticeBoard::receiptPath(profileFolderPath, _connection->noticeScope());
		this->_currentPlatform = bg.startPlatform;
		this->_connection->getMe()->pos.x = bg.startX;
		this->_connection->getMe()->pos.y = bg.platforms[bg.startPlatform].pos.y;

		const auto previousRoom = _roomName;
		this->_roomName = std::string(r.name, strnlen(r.name, sizeof(r.name)));
        _rooftopFireworksTimeline.setRoom(_roomName+"#"+std::to_string(r.bg));
        _rooftopFireworksAudio.stop(); _fireworksState={}; _fireworksActive=false;
		this->_lobbyIdentity = std::string(servHost) + ":" + std::to_string(servPort) + "/" + this->_roomName;
		{
			std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
			if (!resumeGame || status != Lobbies::BATTLE_STATUS_PLAYING || previousRoom != _roomName ||
				(_chatOpponent && _chatOpponent->id == r.id))
				_chatOpponent.reset();
		}
		if (!rejoined) {
			this->_restoreRecentOpponent();
			this->_restoreRecentPlayerSelections();
		}
		this->_queuePlayerName(r.id, std::string(r.realName, strnlen(r.realName, sizeof(r.realName))));
		this->_probeBlocklistServer();
		this->_music = "data/bgm/" + std::string(r.music, strnlen(r.music, sizeof(r.music))) + ".ogg";
		if (scene == ClientReconnect::Scene::Lobby) SokuLib::playBGM(this->_music.c_str());
		if (rejoined) {
			this->_addMessageToList(0x80FFB0, 0, chineseLanguage ? "已重新连接大厅。" : "Reconnected to the lobby.");
			return;
		}
		if (!hasIpv6Map())
			this->_addMessageToList(0xFFFF00, 0, chineseLanguage ? "未加载 IPv6MapSokuMod，因此无法使用 IPv6。" : "IPv6MapSokuMod isn't loaded, so IPv6 will not be supported.");
		else if (isIpv6Available()) {
			this->_addMessageToList(0xFFFF00, 0, chineseLanguage ? "支持 IPv6 连接。" : "IPv6 connectivity is supported.");
#ifdef _DEBUG
			this->_addMessageToList(DEBUG_COLOR, 0, "Your IPv6 Address is: " + getMyIpv6());
#endif
		} else
			this->_addMessageToList(0xFFFF00, 0, chineseLanguage ? "当前环境不支持 IPv6。" : "IPv6 not supported.");
	};
	this->_connection->onError = [this](const std::string &msg){
		if (!_disconnected && _reconnect.schedule(ClientReconnect::Clock::now(),
			_connection->retryableFailure(), _connection->receivedKick())) return;
		this->_openMessageBox(38, localizeLobbyMessage(msg), chineseLanguage ? "内部错误" : "Internal Error", MB_ICONERROR);
	};
	this->_connection->onImpMsg = [this](const std::string &msg){
		this->_openMessageBox(23, localizeLobbyMessage(msg), chineseLanguage ? "服务器通知" : "Notification from server", MB_ICONINFORMATION);
	};
	this->_connection->onMsg = [this](int32_t channel, int32_t player, const std::string &msg, const std::string &senderName){
		if (channel == NoticeBoard::Channel) {
			if (!player && _board.available) _receiveNotice(msg);
			return;
		}
        if(player==0 && msg.find("__fwcap")!=std::string::npos && msg.find("Unknown command")!=std::string::npos) return;
		if (channel == OpponentChat::Channel) {
			uint32_t id;
			std::string name;
			const auto me = this->_connection->getMe();
			if (player == 0 && me && OpponentChat::decode(msg, id, name) && id != me->id) {
				std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
				this->_chatOpponent = ChatOpponent{id, std::move(name)};
			}
			return;
		}
		if (player == 0 && msg.find("__oppchatcap") != std::string::npos &&
			(msg.find("Unknown command") != std::string::npos || msg.find("未知指令") != std::string::npos))
			return;
        if(channel==LobbyNetwork::Channel) {
            if (player!=0) return;
            if (msg.compare(0,2,"Q ")==0) {
                std::istringstream batch(msg.substr(2));
                const auto now=std::chrono::steady_clock::now();
                std::lock_guard<std::mutex> lock(_networkMutex);
                uint32_t id;
                unsigned grade;
                char separator;
                while (batch>>id>>separator>>grade && separator==':' && grade>=1 && grade<=3)
                    _networkStatuses[id]={grade,now};
            }
            return;
        }
        if(player==0 && msg.find("__netcap")!=std::string::npos &&
            (msg.find("Unknown command")!=std::string::npos || msg.find("未知指令")!=std::string::npos)) return;
        if(channel==FireworksControl::Channel) {
            FireworksControl::State state;
            if(player==0 && FireworksControl::State::parse(msg,state) && state.serial>=_fireworksState.serial) {
                if(state.serial!=_fireworksState.serial) { _rooftopFireworksTimeline.reset(); _rooftopFireworksAudio.stop(); }
                _fireworksState=state; _fireworksActive=false;
            }
            return;
        }
		if (channel == Lobbies::BLOCKLIST_CONTROL_CHANNEL && msg == "BLOCKCAP1") {
			// New servers explicitly acknowledge the feature. The sync has already
			// been sent optimistically for compatibility with older block-enabled
			// servers which implement the commands but not the capability reply.
			this->_serverBlocklistSupported = true;
			return;
		}
		if (channel == Lobbies::BLOCKLIST_CONTROL_CHANNEL && msg.compare(0, 9, "BLOCKIP1\t") == 0) {
			auto separator = msg.find('\t', 9);
			if (separator != std::string::npos) {
				auto encodedName = msg.substr(9, separator - 9);
				auto ip = msg.substr(separator + 1);
				std::string name;
				if (encodedName.size() % 2 == 0) {
					auto digit = [](char c) -> int {
						if (c >= '0' && c <= '9') return c - '0';
						if (c >= 'a' && c <= 'f') return c - 'a' + 10;
						if (c >= 'A' && c <= 'F') return c - 'A' + 10;
						return -1;
					};
					for (size_t i = 0; i < encodedName.size(); i += 2) {
						auto high = digit(encodedName[i]);
						auto low = digit(encodedName[i + 1]);
						if (high < 0 || low < 0) {
							name.clear();
							break;
						}
						name.push_back(static_cast<char>((high << 4) | low));
					}
				}
				if (!name.empty() && Blocklist::contains(name) && Blocklist::addIp(name, ip)) {
					this->_syncBlocklistToServer();
				}
			}
			return;
		}
		if (
			player == 0 &&
			msg.find("__block") != std::string::npos &&
			(msg.find("Unknown command") != std::string::npos || msg.find("未知指令") != std::string::npos)
		)
			return;
		bool privateMessage = channel == -1;
		this->_logChatToFile(player, msg);
		this->_showEmoteBubble(player, msg);
		this->_showTextBubble(player, msg, privateMessage);
		std::optional<unsigned> colorOverride;
		bool opponentMessage = false;
		{
			std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
			if (this->_chatOpponent && player != 0 &&
				this->_chatOpponent->id == static_cast<uint32_t>(player) &&
				this->_chatOpponent->name == senderName &&
				(this->_chatOpponent->active || std::chrono::steady_clock::now() < this->_chatOpponent->expiresAt)) {
				colorOverride = opponentChatColor;
				opponentMessage = true;
			}
		}
		const auto me = this->_connection->getMe();
		if (me && player > 0 && static_cast<uint32_t>(player) == me->id)
			colorOverride = ownChatColor;
		const bool autoPopup = chatPopupMode == CHAT_POPUP_ALL || (chatPopupMode == CHAT_POPUP_OPPONENTS && opponentMessage);
		auto endsWith = [&msg](const char *suffix) {
			auto length = strlen(suffix);

			return msg.size() >= length && msg.compare(msg.size() - length, length, suffix) == 0;
		};
		bool playerPresenceMessage = player == 0 && (
			endsWith(" has joined the lobby.") ||
			endsWith(" has disconnected") ||
			msg.find(" has been kicked:") != std::string::npos
		);
		const bool spectating =
			SokuLib::sceneId == SokuLib::SCENE_LOADINGWATCH ||
			SokuLib::sceneId == SokuLib::SCENE_BATTLEWATCH ||
			SokuLib::newSceneId == SokuLib::SCENE_LOADINGWATCH ||
			SokuLib::newSceneId == SokuLib::SCENE_BATTLEWATCH;
		if (chatPopupMode != CHAT_POPUP_NEVER && !playerPresenceMessage && !spectating)
			playSound(49);
		this->_addMessageToList(channel, player, localizeLobbyMessage(msg), colorOverride, autoPopup, opponentMessage);
		this->_saveRecentOpponent();
	};
	this->_connection->onConnectRequest = [this](const std::string &ip, unsigned short port, bool spectate){
        if (spectate && !_skipSpectatorRouteLookup) {
            // Packet callbacks run with Connection's player mutex held.
            // Never query getPlayers() or re-enter connection callbacks here.
            ++_spectatorRouteTicket;
            _spectatorRouteRequest = std::make_pair(ip, port);
            return;
        }
        if (!spectate) { ++_spectatorRouteTicket; _spectatorRouteRequest.reset(); }
		_hostRegistrations.cancel();
		printf("onConnectRequest %s %u %s\n", ip.c_str(), port, spectate ? "true" : "false");
		playSound(57);
		if (!checkIp(ip)) {
			Lobbies::PacketArcadeLeave leave{0};

			this->_connection->send(&leave, sizeof(leave));
			this->_addMessageToList(
				0xFF0000,
				0,
				chineseLanguage ? "连接失败：对方配置的 IP 地址无效（" + ip + "）。" : "Failed to connect: Your opponent's custom IP is invalid (" + ip + ")"
			);
			return;
		}
		this->_addMessageToList(
			0x00FF00,
			0,
			strncmp(ip.c_str(), "127.127.", 8) ?
				(chineseLanguage ? "通过 IPv4 连接。" : "Connect via IPv4.") :
				(chineseLanguage ? "通过 IPv6 连接。" : "Connect via IPv6.")
		);
#ifdef _DEBUG
		this->_addMessageToList(DEBUG_COLOR, 0, "Connecting to " + ip + ":" + std::to_string(port) + (spectate ? " as spectator" : " as a player"));
#endif
		if (spectate)
		{
			this->_connection->getMe()->battleStatus = Lobbies::BATTLE_STATUS_SPECTATING;
			this->_spectatorConnectStartedMs = spectatorClockMilliseconds();
			this->_spectatorConnectPending = true;
		}
		else
			this->_connection->getMe()->battleStatus = Lobbies::BATTLE_STATUS_PLAYING;

		Lobbies::PacketBattleStatusUpdate packet{0, this->_connection->getMe()->battleStatus};

		this->_connection->send(&packet, sizeof(packet));
		_rooftopFireworksAudio.stop(); _fireworksActive=false;
		this->_parent->joinHost(ip.c_str(), port, spectate);
	};
	this->_connection->onHostRequest = [this]{
		_rooftopFireworksAudio.stop(); _fireworksActive=false;
		if (SokuLib::sceneId != SokuLib::SCENE_TITLE)
			return hostPort;

		Lobbies::PacketBattleStatusUpdate packet{0, Lobbies::BATTLE_STATUS_PLAYING};

		this->_connection->send(&packet, sizeof(packet));
		playSound(57);
		this->_connection->getMe()->battleStatus = Lobbies::BATTLE_STATUS_PLAYING;
		if (this->_parent->choice == 0)
			this->_startHosting();
		return hostPort;
	};
	this->_connection->onArcadeEngage = [this](const Player &p, uint32_t id){
		if (id >= this->_machines.size())
			return;
		const auto previous = _arcadeMembership.machineOf(p.id);
		const bool entered = _arcadeMembership.enter(p.id, id);
		if (&p == this->_connection->getMe())
			this->_connection->setConfirmedBattleSeat(_arcadeMembership.count(id) <= 2);
		if (!entered) return;
		if (previous) _refreshMachineOccupancy(*previous);
		_refreshMachineOccupancy(id);
		if (this->_machines[id].playerCount == 1 && &p == this->_connection->getMe() &&
			(p.settings.hostPref & Lobbies::HOSTPREF_ACCEPT_HOSTLIST))
			this->_startHosting();
	};
	this->_connection->onArcadeLeave = [this](const Player &p, uint32_t id){
		// A rejected request has no membership yet, but still needs local cleanup.
		if (id < this->_machines.size() && _arcadeMembership.leave(p.id, id))
			_refreshMachineOccupancy(id);
		auto me = this->_connection->getMe();
		if (me && p.id == me->id) {
			_hostRegistrations.cancel();
			Lobbies::PacketBattleStatusUpdate packet{0, Lobbies::BATTLE_STATUS_IDLE};

			this->_currentMachine = nullptr;
			this->_connection->getMe()->battleStatus = Lobbies::BATTLE_STATUS_IDLE;
			this->_connection->send(&packet, sizeof(packet));
		}
	};
	_requestJoin();
	{
		std::lock_guard<std::mutex> pointerLock(ptrMutex);
		activeMenu = this;
	}
	this->_messageBoxThread = std::thread(&InLobbyMenu::_runWorker, this, &InLobbyMenu::_messageBoxLoop, "message box");
	if (!Original_WndProc)
		Original_WndProc = (WNDPROC) SetWindowLongPtr(SokuLib::window, GWL_WNDPROC, (LONG_PTR) Hooked_WndProc);
	rollback.dismiss();
}

void InLobbyMenu::_requestJoin()
{
	_joinDeadline = ClientReconnect::Clock::now() + std::chrono::seconds(
		(std::min)(uint64_t{300}, static_cast<uint64_t>(lobbyJoinInterval) * lobbyJoinTries));
	_connection->connect();
}

void InLobbyMenu::_resetLobbySession(bool inLobby)
{
	// The gameplay connection is independent. Only touch the native connect
	// menu after the player has returned from select/battle/watch.
	++_spectatorRouteTicket;
	_spectatorRouteRequest.reset();
	_spectatorConnectPending = false;
	if (_hostlist) {
		_hostlist->requestStop();
		_retiredHostlists.emplace_back(std::move(_hostlist));
	}
	_hostlistExitRequested = false;
	if (inLobby) _resetNativeLobby();
	else _resumeNeedsLobbyReset = true;
	_currentMachine = nullptr;
	_currentElevator = nullptr;
	_machines.clear();
	_elevators.clear();
	_arcadeMembership = {};
	_elevatorCtr = _translateAnimation = 0;
	_elevatorOut = _freeCamera = _changeCardHeld = false;
	_board.receiver = {};
	_board.notice = {};
	_board.lines.clear();
	_board.available = _board.open = _board.unread = _board.nearPlayer = false;
	_insideElevator.clear();
	_playersInsideElevator.clear();
	_playersById.clear();
	_playersCopy.clear();
	_extraPlayerData.clear();
	_relativeRatingCards.clear();
	_relativeRatingTarget = _relativeRatingCandidate = UINT32_MAX;
	_relativeRatingF8Override = _relativeRatingPositionInitialized = false;
	_pendingRatingQueries.clear();
	_privateMessageCompletions.clear();
	_serverBlocklistSupported = false;
	_networkRequested = false;
	_nextNetworkReport = {};
	_rooftopFireworksAudio.stop();
	_rooftopFireworksTimeline.reset();
	_clearTextBubbles();
	{
		std::lock_guard<std::mutex> lock(_pendingTextureWorkMutex);
		_pendingPlayerNames.clear();
		_pendingPlayerNameOrder = {};
		_pendingPlayerRemovals.clear();
	}
	{
		std::lock_guard<std::mutex> lock(_playerEmoteBubblesMutex);
		_playerEmoteBubbles.clear();
	}
	{
		std::lock_guard<std::mutex> lock(_networkMutex);
		_networkStatuses.clear();
	}
	{
		std::lock_guard<std::mutex> lock(_recentOpponentMutex);
		if (inLobby) {
			_chatOpponent.reset();
			if (_recentOpponent) _recentOpponent->playerId = 0;
		}
	}
	if (inLobby) _saveRecentOpponent(true);
}

void InLobbyMenu::_resetNativeLobby()
{
	if (_parent->choice == SokuLib::MenuConnect::CHOICE_HOST) {
		const auto saved = SokuLib::inputMgrs.input;
		SokuLib::inputMgrs.input = {};
		SokuLib::inputMgrs.input.b = 1;
		reinterpret_cast<void (__thiscall *)(SokuLib::MenuConnect *)>(0x449160)(_parent);
		SokuLib::inputMgrs.input = saved;
	}
	_parent->choice = 0;
	_parent->subchoice = 0;
	if (messageBox) messageBox->active = false;
	_resumeNeedsLobbyReset = false;
}

bool InLobbyMenu::_processJoining()
{
	const auto scene = reconnectScene();
	if (scene == ClientReconnect::Scene::Other) return true;
	const bool inLobby = scene == ClientReconnect::Scene::Lobby;
	if (_sessionCleanupPending) {
		_sessionCleanupPending = false;
		_resetLobbySession(inLobby);
	}
	if (inLobby) routePendingHotkeys();
	if (inLobby && (_lobbyExitRequested || SokuLib::inputMgrs.input.b == 1)) {
		_disconnected = true;
		return false;
	}
	const auto now = ClientReconnect::Clock::now();
	if (inLobby && _displayedAttempt != _reconnect.attempts) {
		_displayedAttempt = _reconnect.attempts;
		const auto label = (chineseLanguage ? L"正在重连 " : L"Reconnecting ") +
			std::to_wstring(_displayedAttempt) + L"/" + std::to_wstring(ClientReconnect::limit) +
			(chineseLanguage ? L"   B 取消" : L"   B Cancel");
		int texture = 0;
		SokuLib::Vector2i size;
		if (createTextTexture(texture, label.c_str(), lobbyData->getFont(16), {240, 32}, &size)) {
			_loadingText.texture.setHandle(texture, {240, 32});
			_loadingText.setSize({static_cast<unsigned>(size.x), static_cast<unsigned>(size.y)});
			_loadingText.rect.width = size.x;
			_loadingText.rect.height = size.y;
		}
	}
	if (_reconnect.begin(now, scene)) {
		auto next = _connection->freshTransport();
		// Return the old callbacks to the list before installing ours on the
		// new stream. No worker retains callbacks into a destroyed menu.
		_unhook();
		_connection = std::move(next);
		_swapCallbacks();
		_callbacksInstalled = true;
		_connection->startThread();
		_requestJoin();
	} else if (!_reconnect.waiting && now >= _joinDeadline) {
		_connection->joinTimedOut();
	}
	if (inLobby) _loadingGear.setRotation(_loadingGear.getRotation() + 0.1);
	return true;
}

void InLobbyMenu::_messageBoxLoop()
{
		for (;; std::this_thread::sleep_for(std::chrono::milliseconds(100))) {
			// * (char *)0x0089FFDC: is Soku still running
			if (!*(char *)0x0089FFDC)
				return;
			if (reconnectScene() != ClientReconnect::Scene::Lobby) {
				if (_messageBoxStop) return;
				continue;
			}

			std::lock_guard<std::mutex> messageBoxMutexGuard(this->_messageBoxQueueMutex);

			if (this->_messageBoxQueue.empty()) {
				if (!_messageBoxStop)
					continue;
				else
					break;
			}
			const MessageBoxArgs &args = this->_messageBoxQueue.front();
			playSound(args.sound);
			MessageBoxW(SokuLib::window, args.text.c_str(), args.title.c_str(), args.type);
			this->_messageBoxQueue.pop();
		}
}

void InLobbyMenu::_runWorker(void (InLobbyMenu::*work)(), const char *label) noexcept
{
	runClientWorker([&] { (this->*work)(); }, [label](const char *reason) {
		fprintf(stderr, "Lobby %s worker failed: %s\n", label, reason);
	}, [this]() noexcept {
		_disconnected = true;
		_messageBoxStop = true;
		_hostRegistrations.stop();
	});
}

void InLobbyMenu::_connectSpectatorEndpoint(const std::string &ip, unsigned short port)
{
    _skipSpectatorRouteLookup = true;
    ClientConstructionGuard restore([this]() noexcept { _skipSpectatorRouteLookup = false; });
    _connection->onConnectRequest(ip, port, true);
}

void InLobbyMenu::_beginSpectatorRoute(const std::string &ip, unsigned short port)
{
    const auto ticket = ++_spectatorRouteTicket;
    auto me = _connection->getMe();
    std::vector<std::string> names;
    if (me) for (const auto &player : _connection->getPlayers())
        if (player.machineId == me->machineId && player.id != me->id &&
            player.battleStatus == Lobbies::BATTLE_STATUS_PLAYING) names.push_back(player.name);
    std::sort(names.begin(), names.end());
    if (!me || names.size() != 2 || _spectatorRouteLookup.valid()) {
        _connectSpectatorEndpoint(ip, port);
        return;
    }
    const auto url = hostlistUrl;
    const SpectatorRouteResult initial{ticket, me->id, me->machineId, names, ip, port};
    try {
        _spectatorRouteLookup = std::async(std::launch::async, [this, url, initial] {
            auto result = initial;
            try {
                auto response = lobbyData->httpRequest(url, "GET", "", 1500L, false, &_spectatorRouteAlive);
                if (response.size() <= 2 * 1024 * 1024) {
                    auto endpoint = findSpectatorMatch(nlohmann::json::parse(response), initial.names[0], initial.names[1]);
                    if (endpoint) { result.ip = endpoint->first; result.port = endpoint->second; }
                }
            } catch (const std::exception &e) { printf("Spectator list lookup fallback: %s\n", e.what()); }
            return result;
        });
    } catch (const std::exception &) { _connectSpectatorEndpoint(ip, port); }
}

void InLobbyMenu::_pollSpectatorRoute()
{
    if (_spectatorRouteRequest) {
        auto request = std::move(*_spectatorRouteRequest);
        _spectatorRouteRequest.reset();
        if (!_disconnected && _connection->isInit() && _connection->isConnected())
            _beginSpectatorRoute(request.first, request.second);
    }
    if (!_spectatorRouteLookup.valid() ||
        _spectatorRouteLookup.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto result = _spectatorRouteLookup.get();
    auto me = _connection->getMe();
    if (_disconnected || !_connection->isInit() || !_connection->isConnected() || !me || result.ticket != _spectatorRouteTicket ||
        me->id != result.player || me->machineId != result.machine) return;
    std::vector<std::string> names;
    for (const auto &player : _connection->getPlayers())
        if (player.machineId == me->machineId && player.id != me->id &&
            player.battleStatus == Lobbies::BATTLE_STATUS_PLAYING) names.push_back(player.name);
    std::sort(names.begin(), names.end());
    if (names == result.names) _connectSpectatorEndpoint(result.ip, result.port);
}

InLobbyMenu::~InLobbyMenu()
{
	_spectatorRouteAlive = false;
	_hostRegistrations.stop();
	_disconnected = true;
	_messageBoxStop = true;
	ClientConstructionGuard cleanup([this]() noexcept { _finishShutdown(); });
	runClientCleanup("unpublish lobby menu", [this] {
		std::lock_guard<std::mutex> lock(ptrMutex);
		if (activeMenu == this) activeMenu = nullptr;
	});
	runClientCleanup("stop spectator lists", [this] {
		if (_hostlist) _hostlist->requestStop();
		for (auto &hostlist : _retiredHostlists) hostlist->requestStop();
	});
	runClientCleanup("save recent opponent", [this] { _saveRecentOpponent(true); });
	runClientCleanup("save recent selections", [this] { _saveRecentPlayerSelections(); });
	runClientCleanup("release lobby IME", [this] {
		if (immCtx) ImmReleaseContext(SokuLib::window, immCtx);
		immCtx = nullptr;
	});
	runClientCleanup("restore lobby list", [this] {
		_menu->setActive();
		if (!_music.empty()) SokuLib::playBGM("data/bgm/op2.ogg");
	});
}

void InLobbyMenu::_finishShutdown() noexcept
{
    runClientCleanup("stop rooftop audio",[this] { _rooftopFireworksAudio.stop(); _rooftopFireworksTimeline.reset(); });
    runClientCleanup("spectator route lookup", [this] {
        _spectatorRouteAlive = false;
        if (_spectatorRouteLookup.valid()) _spectatorRouteLookup.wait();
    });
	_hostRegistrations.stop();
	runClientCleanup("unpublish lobby menu", [this] {
		std::lock_guard<std::mutex> lock(ptrMutex);
		if (activeMenu == this) activeMenu = nullptr;
	});
	runClientCleanup("restore lobby callbacks", [this] { _unhook(); });
	// Do not leave a pending HELLO behind after cancelling menu construction.
	runClientCleanup("leave lobby", [this] { _connection->disconnect(); });
	runClientCleanup("host thread join", [this] { if (_hostThread.joinable()) _hostThread.join(); });
	runClientCleanup("Konni thread join", [this] { if (_konniThread.joinable()) _konniThread.join(); });
	runClientCleanup("message box thread join", [this] { if (_messageBoxThread.joinable()) _messageBoxThread.join(); });
	runClientCleanup("return lobby textures", [this] { _returnCachedTextures(); });
}

void InLobbyMenu::_refreshMachineOccupancy(unsigned id)
{
	if (id >= _machines.size()) return;
	auto &machine = _machines[id];
	auto &arcades = lobbyData->arcadesFor(this->_background);
	std::lock_guard<std::mutex> lock(machine.mutex);
	const auto previous = machine.playerCount;
	machine.playerCount = _arcadeMembership.count(id);
	if (previous == machine.playerCount) return;
	if (machine.playerCount == 0) {
		machine.animIdle = true;
		machine.animationCtr = 0;
		machine.currentAnim = &arcades.intro;
		machine.animation = machine.currentAnim->frameCount ? machine.currentAnim->frameCount - 1 : 0;
	} else if (machine.playerCount == 1 || previous < 2) {
		machine.animation = 0;
		machine.animationCtr = 0;
		machine.animIdle = false;
		machine.currentAnim = &arcades.select;
		if (machine.playerCount >= 2 && !arcades.game.empty())
			machine.currentAnim = &arcades.game[random() % arcades.game.size()];
	}
}

void InLobbyMenu::_returnCachedTextures()
{
	if (!lobbyData) return;
	for (unsigned i = 0; i < 3; ++i)
		transferLobbyTexture(this->_battleStatus[i].texture, lobbyData->lobbyMenuTextureCache[i]);
	transferLobbyTexture(this->_chatSeat.texture, lobbyData->lobbyMenuTextureCache[3]);
	transferLobbyTexture(this->_messageBox.texture, lobbyData->lobbyMenuTextureCache[4]);
	transferLobbyTexture(this->_loadingGear.texture, lobbyData->lobbyMenuTextureCache[5]);
}

void InLobbyMenu::_()
{
    ++_spectatorRouteTicket;
    _spectatorRouteRequest.reset();
	_hostRegistrations.cancel();
	*(int *)0x882a94 = 0x16;
	if (this->_disconnected || !this->_connection->isInit() || !this->_connection->isConnected())
		return;

	Lobbies::PacketArcadeLeave leave{0};
	Lobbies::PacketBattleStatusUpdate packet{0, Lobbies::BATTLE_STATUS_IDLE};

	this->_connection->send(&packet, sizeof(packet));
	this->_connection->send(&leave, sizeof(leave));
	if (!this->_hostlist) {
		this->_currentMachine = nullptr;
		SokuLib::playBGM(this->_music.c_str());
	} else
		SokuLib::playBGM("data/bgm/op2.ogg");
	*(*(char **)0x89a390 + 20) = false;
	this->_parent->choice = 0;
	this->_parent->subchoice = 0;
	this->_connection->meMutex.lock();
	this->_connection->getMe()->battleStatus = Lobbies::BATTLE_STATUS_IDLE;
	this->_connection->setSpectatingScene(false);
	_resumeNeedsLobbyReset = false;
	this->_connection->meMutex.unlock();
	messageBox->active = false;
}

void InLobbyMenu::_receiveNotice(const std::string &frame)
{
	auto next = _board.receiver.accept(frame);
	if (!next || *next == _board.notice) return;
	_board.notice = std::move(*next);
	_board.lines.clear();
	_board.page = 0;
	// A replacement must be explicitly opened, even if the previous page was visible.
	_board.open = false;
	_board.unread = NoticeBoard::unread(_board.notice, _board.receipt);
}

void InLobbyMenu::_processBoard(const Player &me, bool blocked)
{
	auto &b = _board;
	b.nearPlayer = b.available && !blocked && !_freeCamera && !_currentElevator && !_currentMachine &&
		!_editingText && !_emotePickerOpen && !_quickMessageMenuOpen && _canOpenShortcuts() &&
		static_cast<int>(me.pos.y) == b.pos.y && std::abs(static_cast<int>(me.pos.x) - b.pos.x) <= 54;
	const auto &input = SokuLib::inputMgrs.input;
	if (!b.open) {
		if (!b.nearPlayer || input.a != 1 || std::chrono::steady_clock::now() < _nextArcadeActionAt) return;
		b.open = true;
		b.page = 0;
		playSound(0x28);
		return;
	}
	if (input.b == 1) {
		b.open = false;
		_nextArcadeActionAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
		playSound(0x29);
	} else if ((input.verticalAxis == 1 || input.horizontalAxis == 1) && (b.page + 1) * Board::Rows < b.lines.size()) {
		++b.page;
		playSound(0x27);
	} else if ((input.verticalAxis == -1 || input.horizontalAxis == -1) && b.page) {
		--b.page;
		playSound(0x27);
	}
}

void InLobbyMenu::_renderBoardPanel()
{
	auto &b = _board;
	if (!b.available || _hostlist || _shortcuts.visible || (!b.open && !b.nearPlayer)) return;
	using Color = SokuLib::Color;
	const Color gold{255, 218, 151, 255}, ivory{251, 239, 219, 255};
	auto box = [](int x, int y, unsigned w, unsigned h, Color fill, Color border) {
		SokuLib::DrawUtils::RectangleShape rect;
		rect.setPosition({x, y});
		rect.setSize({w, h});
		rect.setFillColor(fill);
		rect.setBorderColor(border);
		rect.draw();
	};
	auto label = [&](size_t index, const std::wstring &text, int x, int y, int height, Color color) {
		auto &cached = b.labels[index];
		auto &sprite = cached.sprite;
		if (cached.text != text || !sprite.texture.hasTexture()) {
			int texture = 0;
			SokuLib::Vector2i size;
			if (!createTextTexture(texture, text.c_str(), lobbyData->getFont(height), {520, 26}, &size))
				return false;
			sprite.texture.setHandle(texture, {520, 26});
			sprite.rect = {0, 0, size.x, size.y};
			sprite.setSize(size.to<unsigned>());
			cached.text = text;
		}
		sprite.setPosition({x < 0 ? 320 - static_cast<int>(sprite.getSize().x) / 2 : x, y});
		sprite.tint = color;
		sprite.draw();
		return true;
	};
	if (!b.open) {
		box(245, 8, 150, 24, {66, 27, 39, 238}, {190, 137, 86, 255});
		label(0, chineseLanguage ? L"A  查看公告" : L"A  View notices", -1, 12, 14, ivory);
		return;
	}
	if (b.lines.empty() && !b.notice.text.empty()) {
		auto text = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(b.notice.text);
		std::replace(text.begin(), text.end(), L'\t', L' ');
		std::wistringstream paragraphs(text);
		std::wstring line;
		while (std::getline(paragraphs, line)) {
			if (!line.empty() && line.back() == L'\r') line.pop_back();
			if (line.empty()) b.lines.emplace_back();
			for (size_t start = 0; start < line.size();) {
				auto fit = getTextFit(line.c_str() + start, lobbyData->getFont(16), 488);
				if (!fit) fit = 1;
				const auto last = line[start + fit - 1];
				if (last >= 0xD800 && last <= 0xDBFF && start + fit < line.size()) {
					if (fit == 1) ++fit;
					else --fit;
				}
				b.lines.push_back(line.substr(start, fit));
				start += fit;
			}
		}
	}
	const size_t pages = (std::max)(size_t{1}, (b.lines.size() + Board::Rows - 1) / Board::Rows);
	box(0, 0, 640, 480, {6, 7, 16, 112}, {6, 7, 16, 112});
	box(48, 48, 544, 384, {33, 24, 35, 252}, {204, 151, 90, 255});
	box(50, 50, 540, 43, {96, 34, 49, 255}, {96, 34, 49, 255});
	label(1, chineseLanguage ? L"大厅公告" : L"Lobby notices", 74, 60, 18, gold);
	label(2, std::to_wstring(b.page + 1) + L" / " + std::to_wstring(pages), 494, 63, 14, gold);
	bool drawn = true;
	if (b.lines.empty())
		label(3, chineseLanguage ? L"暂无公告" : L"No notices", -1, 220, 16, ivory);
	for (size_t i = 0; i < Board::Rows; ++i) {
		const auto row = b.page * Board::Rows + i;
		if (row >= b.lines.size()) break;
		if (b.lines[row].find_first_not_of(L" ") != std::wstring::npos)
			drawn &= label(3 + i, b.lines[row], 74, 104 + static_cast<int>(i) * 22, 16, ivory);
	}
	label(0, chineseLanguage ? L"方向键 翻页      B / Esc 返回" : L"Arrows  Page      B / Esc  Back", -1, 401, 14, gold);
	if (b.unread && drawn && b.page + 1 == pages) {
		b.unread = false;
		if (!NoticeBoard::markRead(b.notice, b.receipt))
			fprintf(stderr, "Could not save notice board read status\n");
	}
}

int InLobbyMenu::onProcess()
{
	ClientPerformance::Scope performance(ClientPerformance::Stage::LobbyUpdate);
	this->_retiredHostlists.erase(std::remove_if(
		this->_retiredHostlists.begin(),
		this->_retiredHostlists.end(),
		[](const std::unique_ptr<SmallHostlist> &hostlist) {
			return hostlist->isStopped();
		}
	), this->_retiredHostlists.end());
	if (this->_disconnected)
		return false;
	try {
		this->_menu->execUiCallbacks();
		if (_resumeNeedsLobbyReset && reconnectScene() == ClientReconnect::Scene::Lobby) {
			if (_connection->isInit()) this->_();
			else _resetNativeLobby();
		}
		if (!this->_connection->isInit()) return _processJoining();

		const bool wasReading = _board.open;
		const auto previousShortcuts = this->_shortcuts;
		this->routePendingHotkeys();
		const bool shortcutInput = previousShortcuts.visible || this->_shortcuts.visible;
		const bool pageChanged = previousShortcuts.visible != this->_shortcuts.visible ||
			previousShortcuts.currentPage() != this->_shortcuts.currentPage() ||
			previousShortcuts.directQuick != this->_shortcuts.directQuick;
		this->_updateShortcuts(!pageChanged);
		if (shortcutInput)
			SokuLib::inputMgrs.input = {};

		std::unique_lock<std::mutex> meMutexLock(this->_connection->meMutex);
		auto inputs = SokuLib::inputMgrs.input;
		auto me = this->_connection->getMe();
		if (this->_translateAnimation) {
			if (this->_translateAnimation)
				this->_translate += this->_translateStep;
			this->_translateAnimation--;
		}
		memset(&SokuLib::inputMgrs.input, 0, sizeof(SokuLib::inputMgrs.input));
		// We call MenuConnect::onProcess directly because we don't want to trigger any hook.
		// After all, we are not technically inside the connect menu.
		reinterpret_cast<void (__thiscall *)(SokuLib::MenuConnect *)>(0x449160)(this->_parent);
		SokuLib::inputMgrs.input = inputs;
		if (this->_hostlist && (this->_hostlistExitRequested || !this->_hostlist->update())) {
			this->_hostlistExitRequested = false;
			SokuLib::playBGM(this->_music.c_str());
			this->_hostlist->requestStop();
			this->_retiredHostlists.emplace_back(std::move(this->_hostlist));
			this->_currentMachine = nullptr;
			this->_nextArcadeActionAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
			playSound(0x29);
			return true;
		}
		this->updateChat(false);
        _pollSpectatorRoute();
		if (this->_spectatorConnectPending.load(std::memory_order_relaxed)) {
			const bool enteredSpectatorScene =
				SokuLib::sceneId == SokuLib::SCENE_BATTLEWATCH ||
				SokuLib::newSceneId == SokuLib::SCENE_BATTLEWATCH;
			if (enteredSpectatorScene)
				this->_spectatorConnectPending.store(false, std::memory_order_relaxed);
			else if (spectatorClockMilliseconds() - this->_spectatorConnectStartedMs.load(std::memory_order_relaxed) >=
				std::chrono::duration_cast<std::chrono::milliseconds>(SPECTATOR_CONNECT_TIMEOUT).count()) {
				// The native game waits much longer for a dead spectator endpoint.
				// Route the timeout through the existing connection-failed cleanup.
				this->_parent->choice = SokuLib::MenuConnect::CHOICE_ASSIGN_IP_CONNECT;
				this->_parent->subchoice = 10;
			}
		}
		if (this->_parent->choice > 0) {
			if (this->_parent->subchoice == 5) { //Already Playing
				this->_parent->notSpectateFlag = !this->_parent->notSpectateFlag;
				this->_parent->join();
			} else if (this->_parent->subchoice == 10) { //Connect Failed
				_hostRegistrations.cancel();
				const bool spectatorFailure = this->_spectatorConnectPending.exchange(false, std::memory_order_relaxed);
				Lobbies::PacketArcadeLeave leave{0};

				this->_connection->send(&leave, sizeof(leave));
				if (!this->_hostlist)
					this->_currentMachine = nullptr;

				Lobbies::PacketBattleStatusUpdate packet{0, Lobbies::BATTLE_STATUS_IDLE};

				this->_connection->send(&packet, sizeof(packet));
				me->battleStatus = Lobbies::BATTLE_STATUS_IDLE;
				*(*(char **)0x89a390 + 20) = false;
				if (spectatorFailure) {
					auto message = chineseLanguage ? "当前对局无法观战。" : "This match cannot be spectated.";
					this->_addMessageToList(0xFF0000, 0, message);
					if (this->_hostlist)
						this->_hostlist->showStatusError(message);
				} else
					this->_addMessageToList(
						0xFF0000,
						0,
						chineseLanguage ?
							(this->_parent->subchoice == 5 ? "连接对手失败：对方已经开始游戏。" : "连接对手失败：网络连接失败。") :
							("Failed connecting to opponent: " + std::string(this->_parent->subchoice == 5 ? "They are already playing" : "Connection failed"))
					);
				this->_parent->choice = 0;
				this->_parent->subchoice = 0;
				messageBox->active = false;
			}
		}
		if (this->_lobbyExitRequested) {
			this->_lobbyExitRequested = false;
			playSound(0x29);
			if (!this->_editingText) {
				meMutexLock.unlock();
				this->_unhook();
				this->_connection->disconnect();
				if (this->_parent->choice == SokuLib::MenuConnect::CHOICE_HOST) {
					memset(&SokuLib::inputMgrs.input, 0, sizeof(SokuLib::inputMgrs.input));
					SokuLib::inputMgrs.input.b = 1;
					reinterpret_cast<void (__thiscall *)(SokuLib::MenuConnect *)>(0x449160)(this->_parent);
					SokuLib::inputMgrs.input = inputs;
				}
				this->_parent->choice = 0;
				this->_parent->subchoice = 0;
				return false;
			}
		}

		auto &bg = lobbyData->backgrounds[this->_background];

		_processBoard(*me, shortcutInput || (wasReading && !_board.open));
		if (wasReading || _board.open)
			SokuLib::inputMgrs.input = {};
		const bool changeCardHeld = SokuLib::inputMgrs.input.changeCard != 0;
		const bool cameraControlsAllowed = !this->_editingText && !this->_emotePickerOpen && !this->_quickMessageMenuOpen && !shortcutInput;
		if (cameraControlsAllowed && changeCardHeld && !this->_changeCardHeld)
			this->_freeCamera = !this->_freeCamera;
		this->_changeCardHeld = changeCardHeld;

		if (this->_freeCamera) {
			int amount = 32;

			if (me->dir & 0b1111) {
				me->dir &= 0b10000;

				Lobbies::PacketMove m{0, me->dir};

				this->_connection->send(&m, sizeof(m));
			}
			if (!cameraControlsAllowed)
				amount = 0;
			else if (SokuLib::inputMgrs.input.d)
				amount = 64;
			if (SokuLib::inputMgrs.input.horizontalAxis < 0)
				this->_camera.x -= amount;
			else if (SokuLib::inputMgrs.input.horizontalAxis > 0)
				this->_camera.x += amount;
			if (SokuLib::inputMgrs.input.verticalAxis < 0)
				this->_camera.y -= amount;
			else if (SokuLib::inputMgrs.input.verticalAxis > 0)
				this->_camera.y += amount;

			if (this->_camera.x < 320)
				this->_camera.x = 320;
			else if (this->_camera.x > bg.size.x - 320)
				this->_camera.x = bg.size.x - 320;
			if (this->_camera.y < 340)
				this->_camera.y = 340;
			else if (this->_camera.y > bg.size.y - 140)
				this->_camera.y = bg.size.y - 140;
		} else if (this->_currentElevator) {
			bool elevatorChanged = false;

			if (
				this->_currentElevator->pos.x != me->pos.x ||
				(this->_elevatorCtr != (this->_elevatorOut ? 0 : 30) && this->_currentElevator->state == 2)
			) {
				int diff = me->pos.x - this->_currentElevator->pos.x;

				if (std::abs(diff) <= PLAYER_H_SPEED)
					me->pos.x = this->_currentElevator->pos.x;
				else
					me->pos.x -= std::copysign(PLAYER_H_SPEED, diff);
				if ((me->dir & 0b1111) != 0b0011) {
					me->dir &= 0b10000;
					me->dir |= 0b00011;

					Lobbies::PacketMove m{0, me->dir};

					this->_connection->send(&m, sizeof(m));
				}
				if (diff == 0);
				else if (diff > 0)
					me->dir |= 0b10000;
				else
					me->dir &= 0b01111;
			} else if (me->dir & 0b1111) {
				me->dir &= 0b10000;

				Lobbies::PacketMove m{0, me->dir};

				this->_connection->send(&m, sizeof(m));
			}
			switch (this->_currentElevator->state) {
			case 0:
				if (SokuLib::inputMgrs.input.b == 1 || SokuLib::inputMgrs.input.a == 1) {
					this->_elevatorOut = true;
					this->_currentElevator->state = 1;
					break;
				}
				if (SokuLib::inputMgrs.input.horizontalAxis == 1) {
					if (this->_currentElevator->links.rightLink) {
						this->_currentPlatform = this->_currentElevator->links.rightLink->platform;
						this->_currentElevator = &this->_elevators[this->_currentElevator->links.rightLink->elevator];
						playSound(0x27);
						elevatorChanged = true;
					}
				} else if (SokuLib::inputMgrs.input.horizontalAxis == -1) {
					if (this->_currentElevator->links.leftLink) {
						this->_currentPlatform = this->_currentElevator->links.leftLink->platform;
						this->_currentElevator = &this->_elevators[this->_currentElevator->links.leftLink->elevator];
						playSound(0x27);
						elevatorChanged = true;
					}
				} else if (SokuLib::inputMgrs.input.verticalAxis == -1) {
					if (this->_currentElevator->links.upLink) {
						this->_currentPlatform = this->_currentElevator->links.upLink->platform;
						this->_currentElevator = &this->_elevators[this->_currentElevator->links.upLink->elevator];
						playSound(0x27);
						elevatorChanged = true;
					}
				} else if (SokuLib::inputMgrs.input.verticalAxis == 1) {
					if (this->_currentElevator->links.downLink) {
						this->_currentPlatform = this->_currentElevator->links.downLink->platform;
						this->_currentElevator = &this->_elevators[this->_currentElevator->links.downLink->elevator];
						playSound(0x27);
						elevatorChanged = true;
					}
				}
				if (elevatorChanged) {
					SokuLib::Vector2i afterTranslate;

					if (this->_currentElevator->pos.x < 320)
						afterTranslate.x = 0;
					else if (this->_currentElevator->pos.x > bg.size.x - 320)
						afterTranslate.x = 640 - bg.size.x;
					else
						afterTranslate.x = 320 - this->_currentElevator->pos.x;
					afterTranslate.y = 340 - this->_currentElevator->pos.y;
					this->_translateAnimation = 15;
					this->_translateTarget = afterTranslate;
					this->_translateStep = {
						(int)(this->_translateTarget.x - this->_translate.x) / (int)this->_translateAnimation,
						(int)(this->_translateTarget.y - this->_translate.y) / (int)this->_translateAnimation
					};
				}
				me->pos.x = this->_currentElevator->pos.x;
				me->pos.y = this->_currentElevator->pos.y;
				break;
			case 2:
				if (!this->_elevatorOut) {
					if (std::find(this->_insideElevator.begin(), this->_insideElevator.end(), me->id) == this->_insideElevator.end())
						this->_insideElevator.push_back(me->id);
					if (this->_elevatorCtr < 30) {
						this->_elevatorCtr++;
						this->_zoom = 1 - (this->_elevatorCtr / 60.f);
						break;
					}
					this->_currentElevator->state = 3;
				} else {
					if (this->_elevatorCtr > 0) {
						this->_elevatorCtr--;
						this->_zoom = 1 - (this->_elevatorCtr / 60.f);
						break;
					}
					this->_insideElevator.erase(std::find(this->_insideElevator.begin(), this->_insideElevator.end(), me->id));
					this->_currentElevator->state = 3;
					this->_currentElevator = nullptr;
					this->_elevatorOut = false;
				}
				break;
			default:
				break;
			}
		} else if (!this->_currentMachine && !this->_editingText) {
			if (
				SokuLib::inputMgrs.input.a == 1 &&
				std::chrono::steady_clock::now() >= this->_nextArcadeActionAt
			) {
				for (auto &machine : this->_machines) {
					if (me->pos.x < machine.pos.x - machine.skin.sprite.getSize().x / 2)
						continue;
					if (me->pos.y < machine.pos.y)
						continue;
					if (me->pos.x > machine.pos.x + machine.skin.sprite.getSize().x / 2)
						continue;
					if (me->pos.y > machine.pos.y + machine.skin.sprite.getSize().y)
						continue;
					if (machine.id != UINT32_MAX) {
						auto blockedPlayer = this->_getBlacklistedBattlePlayer(machine.id);

						if (blockedPlayer) {
							this->_addMessageToList(
								0xFF0000,
								0,
								chineseLanguage
									? "无法加入：" + *blockedPlayer + " 在你的黑名单中。"
									: "Cannot join: " + *blockedPlayer + " is in your blacklist."
							);
							goto touched;
						}
					}
					this->_currentMachine = &machine;
					playSound(0x28);
					if (machine.id == UINT32_MAX) {
						this->_hostlist.reset(new SmallHostlist(0.6, {128, 48}, this->_parent));
						SokuLib::playBGM("data/bgm/op2.ogg");
						for (auto &achievement : lobbyData->achievementByRequ["old_arcade"])
							if (!achievement->awarded) {
								achievement->awarded = true;
								lobbyData->achievementAwardQueue.push_back(achievement);
							}
						goto touched;
					}

					Lobbies::PacketGameRequest packet{machine.id};
					Lobbies::PacketBattleStatusUpdate p{0, Lobbies::BATTLE_STATUS_WAITING};

					this->_nextArcadeActionAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
					me->battleStatus = Lobbies::BATTLE_STATUS_WAITING;
					this->_connection->send(&packet, sizeof(packet));
					this->_connection->send(&p, sizeof(p));
					goto touched;
				}
			touched:
				for (auto &elevator : this->_elevators) {
					if (me->pos.x < elevator.pos.x - elevator.skin.cage.width / 2)
						continue;
					if (me->pos.y < elevator.pos.y)
						continue;
					if (me->pos.x > elevator.pos.x + elevator.skin.cage.width / 2)
						continue;
					if (me->pos.y > elevator.pos.y + elevator.skin.cage.height)
						continue;
					this->_currentElevator = &elevator;
					this->_currentElevator->state = 1;
					playSound(0x28);
					break;
				}
			}

			auto newDir = me->dir;

			if (SokuLib::inputMgrs.input.horizontalAxis) {
				if (SokuLib::inputMgrs.input.horizontalAxis < 0 && me->pos.x < PLAYER_H_SPEED) {
					playSound(0x29);
					meMutexLock.unlock();
					this->_connection->disconnect();
					return false;
				}
				newDir &= 0b01100;
				newDir |= 0b00001 << (SokuLib::inputMgrs.input.horizontalAxis < 0 ? 1 : 0);
				if (SokuLib::inputMgrs.input.horizontalAxis < 0)
					newDir |= 0b10000;

				auto &platform = bg.platforms[this->_currentPlatform];

				if (me->pos.x <= platform.pos.x) {
					newDir &= 0b11101;
					me->pos.x = platform.pos.x;
				}
				if (me->pos.x >= platform.pos.x + platform.width) {
					newDir &= 0b11110;
					me->pos.x = platform.pos.x + platform.width;
				}
			} else
				newDir &= 0b11100;
			if (SokuLib::inputMgrs.input.d == 0)
				newDir &= ~0b100000;
			else
				newDir |= 0b100000;
			me->pos.y = bg.platforms[this->_currentPlatform].pos.y;
			if (newDir != me->dir) {
				me->dir = newDir;
				Lobbies::PacketMove l{0, me->dir};
				this->_connection->send(&l, sizeof(l));
			}
		} else {
			if (me->dir & 0b1111) {
				me->dir &= 0b10000;

				Lobbies::PacketMove m{0, me->dir};

				this->_connection->send(&m, sizeof(m));
			}
			if (
				SokuLib::inputMgrs.input.b == 1 &&
				!this->_editingText &&
				!this->_hostlist &&
				std::chrono::steady_clock::now() >= this->_nextArcadeActionAt
			) {
				Lobbies::PacketArcadeLeave l{0};
				_hostRegistrations.cancel();
				Lobbies::PacketBattleStatusUpdate p{0, Lobbies::BATTLE_STATUS_IDLE};

				this->_nextArcadeActionAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
				this->_connection->send(&p, sizeof(p));
				this->_connection->send(&l, sizeof(l));
				me->battleStatus = Lobbies::BATTLE_STATUS_IDLE;
				this->_currentMachine = nullptr;
				if (this->_parent->choice == SokuLib::MenuConnect::CHOICE_HOST) {
					memset(&SokuLib::inputMgrs.input, 0, sizeof(SokuLib::inputMgrs.input));
					SokuLib::inputMgrs.input.b = 1;
					reinterpret_cast<void (__thiscall *)(SokuLib::MenuConnect *)>(0x449160)(this->_parent);
					SokuLib::inputMgrs.input = inputs;
				} else
					playSound(0x29);
				this->_parent->choice = 0;
				this->_parent->subchoice = 0;
				messageBox->active = false;
			}
		}
		for (auto &machine : this->_machines) {
			machine.mutex.lock();
			if (machine.animIdle)
				goto checkSkinAnim;
			machine.animationCtr++;
			if (machine.animationCtr < 60 / machine.currentAnim->frameRate)
				goto checkSkinAnim;
			machine.animationCtr = 0;
			machine.animation++;
			if (machine.animation < machine.currentAnim->frameCount)
				goto checkSkinAnim;
			if (machine.currentAnim->loop)
				machine.animation = 0;
			else {
				machine.animIdle = true;
				machine.animation--;
			}
		checkSkinAnim:
			machine.skinAnimationCtr++;
			if (machine.skinAnimationCtr < 60 / machine.skin.frameRate)
				goto done;
			machine.skinAnimationCtr = 0;
			machine.skinAnimation++;
			if (machine.skinAnimation < machine.skin.frameCount)
				goto done;
			machine.skinAnimation = 0;
		done:
			machine.mutex.unlock();
		}
		for (auto &elevator : this->_elevators) {
			elevator.skinAnimationCtr += elevator.skin.frameRate;
			if (elevator.skinAnimationCtr < 60)
				goto checkAnim;
			while (elevator.skinAnimationCtr >= 60) {
				elevator.skinAnimationCtr -= 60;
				elevator.skinAnimation++;
				if (elevator.skinAnimation < elevator.skin.frameCount)
					continue;
				elevator.skinAnimation = 0;
			}
		checkAnim:
			if (elevator.state == 1) {
				elevator.animation++;
				if (elevator.animation >= 30) {
					elevator.animation = 30;
					elevator.state = 2;
				}
			}
			if (elevator.state == 3) {
				elevator.animation--;
				if (elevator.animation <= 0) {
					elevator.animation = 0;
					elevator.state = 0;
				}
			}
		}

		this->_connection->updatePlayers(lobbyData->avatars);
		if (!this->_freeCamera)
			this->_camera = me->pos;
		if (this->_connection->isInit() && !this->_translateAnimation) {
			if (this->_camera.x < 320)
				this->_translate.x = 0;
			else if (this->_camera.x > bg.size.x - 320)
				this->_translate.x = 640 - bg.size.x;
			else
				this->_translate.x = 320 - this->_camera.x;
			this->_translate.y = 340 - this->_camera.y;
		}
		this->_playersCopy = this->_connection->getPlayers();
		this->_playersById.clear();
		this->_playersById.reserve(this->_playersCopy.size());
		for (const auto &player : this->_playersCopy)
			this->_playersById.emplace(player.id, &player);
		this->_updateNetworkSignal();
		this->_updateRelativeRatingTarget();
		this->_playersInsideElevator.clear();
		this->_playersInsideElevator.reserve(this->_insideElevator.size());
		this->_playersInsideElevator.insert(this->_insideElevator.begin(), this->_insideElevator.end());
		this->_updateRecentOpponent();
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        _fireworksActive=SokuLib::sceneId==SokuLib::SCENE_TITLE && _rooftopFireworksEnabled && bg.rooftopFireworks && _fireworksState.active(now);
        if(_fireworksActive) {
            const auto elapsed=now-_fireworksState.start;
            const auto clock=_fireworksState.start-_fireworksState.start%RooftopFX::SharedTimeline::kSegmentMilliseconds+elapsed;
            _rooftopFireworksTimeline.update(_rooftopFireworks,clock);
            const auto listener=_connection->getMe()->pos;
            const auto scene = bg.mansionV2 ? RooftopFX::MansionV2Lighting : RooftopFX::SceneLighting{};
            _rooftopFireworksAudio.update(_rooftopFireworks,{float(listener.x) - scene.offsetX,float(listener.y)},_rooftopSoundEnabled && listener.y<2100 && _rooftopFireworksTimeline.ready(),gameSeGain());
        } else _rooftopFireworksAudio.stop();
		return true;
	} catch (std::exception &e) {
		MessageBoxA(
			SokuLib::window,
			(
				"Error updating in game lobby. You have been kicked from the lobby.\n"
				"Please, report this error.\n"
				"\n"
				"Error:\n" +
				std::string(e.what())
			).c_str(),
			"SokuLobby error",
			MB_ICONERROR
		);
		return false;
	}
}

int InLobbyMenu::onRender()
{
	ClientPerformance::Scope performance(ClientPerformance::Stage::LobbyRender);
	_samplePerformance();
	struct RenderFlag {
		bool &flag;
		RenderFlag(bool &value) : flag(value) { flag = true; }
		~RenderFlag() { flag = false; }
	} renderFlag(this->_inLobbyRender);
	// One shared start budget for names, bubbles, chat and optional menu labels.
	this->_textureTimeRemaining = std::chrono::milliseconds(3);
	this->_textureJobsRemaining = 4;
	if (this->_disconnected)
		return 0;
	try {
		if (!this->_connection->isInit()) {
			this->_messageBox.draw();
			this->_loadingText.draw();
			this->_loadingGear.setRotation(-this->_loadingGear.getRotation());
			this->_loadingGear.setPosition({412, 227});
			this->_loadingGear.draw();
			this->_loadingGear.setRotation(-this->_loadingGear.getRotation());
			this->_loadingGear.setPosition({412 + 23, 227 - 18});
			this->_loadingGear.draw();
			return 0;
		}
		this->_textureDeadline = std::chrono::steady_clock::now() + this->_textureTimeRemaining;
		this->_processPendingTextureWork();
		this->_textureTimeRemaining = (std::max)(std::chrono::steady_clock::duration::zero(),
			this->_textureDeadline - std::chrono::steady_clock::now());

		if (_hostlist && _currentMachine && _currentMachine->id == UINT32_MAX) {
			_renderMachineOverlay();
			_renderShortcuts();
			return 0;
		}

		auto &bg = lobbyData->backgrounds[this->_background];

		SokuLib::DrawUtils::RectangleShape rect2;
#ifdef _DEBUG
		SokuLib::DrawUtils::RectangleShape rect;

		rect.setBorderColor(SokuLib::Color::White);
		rect.setFillColor(SokuLib::Color{0xFF, 0xFF, 0xFF, 0xA0});
#endif
		rect2.setBorderColor(SokuLib::Color::Black);
		rect2.setFillColor(SokuLib::Color{0x00, 0x00, 0x00, 0xA0});

		auto oldTranslate = this->_translate;
		const float elevatorZoom = this->_zoom;
		if (this->_freeCamera || defaultWideView)
			this->_zoom = 0.5f; // Fully entered elevator zoom (1 - 30 / 60).

		this->_translate.x -= 320;
		this->_translate.x *= this->_zoom;
		this->_translate.x += 320;
		if (this->_translate.x > 0)
			this->_translate.x = 0;
		if (this->_translate.x < 640 - bg.size.x * this->_zoom)
			this->_translate.x = 640 - bg.size.x * this->_zoom;

		this->_translate.y -= 340;
		this->_translate.y *= this->_zoom;
		this->_translate.y += 340;
		if (this->_translate.y > 0)
			this->_translate.y = 0;
		if (this->_translate.y < 480 - bg.size.y * this->_zoom)
			this->_translate.y = 480 - bg.size.y * this->_zoom;
		auto fireworksScene = bg.mansionV2 ? RooftopFX::MansionV2Lighting : RooftopFX::SceneLighting{};
		const bool showRooftopFireworks = this->_fireworksActive && bg.rooftopFireworks &&
			this->_rooftopFireworksTimeline.ready();
		const auto timestamp = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
		std::tm localTime{};
		const bool hasLocalTime = localtime_s(&localTime, &timestamp) == 0;
		const bool localNight = bg.mansionV2 && hasLocalTime &&
			(localTime.tm_hour < 6 || localTime.tm_hour >= 18);
		const bool nightLighting = localNight || showRooftopFireworks;
		fireworksScene.flashEnabled = showRooftopFireworks;
		const bool rooftopInView = this->_translate.y < 480 && this->_translate.y + fireworksScene.roofFadeEnd * this->_zoom > 0;
		const SokuLib::Color rooftopAmbient{108, 116, 159, 255};
		const SokuLib::Color interiorAmbient{245, 247, 252, 255};
		auto drawRooftopProp = [&](SokuLib::DrawUtils::Sprite &sprite, float worldY) {
			const auto original = sprite.tint;
			if (nightLighting && fireworksScene.applyNightAmbient) {
				const SokuLib::Color roofDeckPropAmbient{232, 208, 190, 255};
				const bool onRoofDeck = !showRooftopFireworks && worldY >= 1040.f && worldY <= fireworksScene.roofFadeStart;
				const auto &ambient = onRoofDeck ? roofDeckPropAmbient :
					(worldY <= fireworksScene.roofFadeStart ? rooftopAmbient : interiorAmbient);
				sprite.tint.r = static_cast<unsigned char>(original.r * ambient.r / 255);
				sprite.tint.g = static_cast<unsigned char>(original.g * ambient.g / 255);
				sprite.tint.b = static_cast<unsigned char>(original.b * ambient.b / 255);
			}
			sprite.draw();
			sprite.tint = original;
		};
		auto drawRooftopAvatar = [&](SokuLib::DrawUtils::Sprite &sprite, float worldX, float worldY) {
			bool relit = false;
			if (showRooftopFireworks && rooftopInView && worldY >= 950.f && worldY <= 1100.f) {
				const auto textureSize = sprite.texture.getSize();
				// Keep the game's texture-manager cache and captured D3D state in
				// agreement when consecutive players use the same sprite sheet.
				sprite.texture.activate();
				relit = this->_rooftopFireworksRenderer.beginAvatar(
					SokuLib::pd3dDev, this->_rooftopFireworks, worldX, worldY,
					static_cast<float>(textureSize.x), static_cast<float>(textureSize.y),
					static_cast<float>(sprite.rect.left), static_cast<float>(sprite.rect.top),
					static_cast<float>(sprite.rect.width), static_cast<float>(sprite.rect.height),
					sprite.getMirroring().x, sprite.getSize().y / (std::max)(this->_zoom, 0.05f), fireworksScene.offsetX);
			}
			sprite.draw();
			if (relit)
				this->_rooftopFireworksRenderer.endAvatar(SokuLib::pd3dDev);
		};
		bg.prepareCustomImages(lobbyBackgroundMode);
		const bool simpleBackground = lobbyBackgroundMode == SimpleLobbyBackground;
		for (auto &layer : bg.layers) {
			if (layer.type == LobbyData::LAYERTYPE_IMAGE) {
				const bool simpleSurface = simpleBackground && layer.fireworksSurface &&
					bg.simpleBackground.texture.hasTexture();
				auto *image = simpleSurface ? &bg.simpleBackground : bg.imageFor(layer.image);
				SokuLib::Vector2i tsize = {
					static_cast<int>(image->getSize().x * this->_zoom - 640),
					static_cast<int>(image->getSize().y * this->_zoom - 480)
				};
				SokuLib::Vector2i bsize = {
					static_cast<int>(bg.size.x * this->_zoom - 640),
					static_cast<int>(bg.size.y * this->_zoom - 480)
				};
				auto translate = this->_translate;

				translate.x = bsize.x ? translate.x * tsize.x / bsize.x : 0;
				translate.y = bsize.y ? translate.y * tsize.y / bsize.y : 0;

				auto s = image->getSize();

				image->setSize((s * this->_zoom).to<unsigned>());
				image->setPosition(translate);
				bool relitSurface = false;
				if (nightLighting && layer.fireworksSurface) {
					image->texture.activate();
					const auto textureSize = image->texture.getSize();
					auto materialScene = fireworksScene;
					materialScene.simpleMaterial = simpleSurface;
					relitSurface = this->_rooftopFireworksRenderer.beginMaterial(
						SokuLib::pd3dDev, this->_rooftopFireworks,
						static_cast<float>(s.x), static_cast<float>(s.y),
						static_cast<float>(textureSize.x), static_cast<float>(textureSize.y), materialScene);
				}
				const auto originalTint = image->tint;
				if (nightLighting && bg.daylight) {
					if (layer.fireworksSky)
						image->tint = SokuLib::Color{56, 68, 106, 255};
					else if (layer.fireworksSurface && fireworksScene.applyNightAmbient)
						image->tint = relitSurface ? rooftopAmbient : interiorAmbient;
				}
				image->draw();
				image->tint = originalTint;
				if (relitSurface)
					this->_rooftopFireworksRenderer.endMaterial(SokuLib::pd3dDev);
				if (showRooftopFireworks && rooftopInView && layer.fireworksSky)
					this->_rooftopFireworksRenderer.drawSky(
						SokuLib::pd3dDev, this->_rooftopFireworks,
						static_cast<float>(this->_translate.x) + fireworksScene.offsetX * this->_zoom,
						static_cast<float>(this->_translate.y), this->_zoom);

				image->setSize(s);
				continue;
			}
			if (layer.type == LobbyData::LAYERTYPE_CLOCK && bg.clock) {
				auto timeInfo = hasLocalTime ? &localTime : nullptr;

				if (timeInfo) {
					auto drawHand = [&](SokuLib::DrawUtils::Sprite *original, double rotation) {
						if (!original) return;
						auto &hand = *bg.imageFor(original);
						const auto size = hand.getSize();
						hand.setSize((size * this->_zoom).to<unsigned>());
						hand.setPosition((bg.clock->center * this->_zoom - hand.getSize() / 2 + this->_translate).to<int>());
						hand.setRotation(rotation);
						drawRooftopProp(hand, static_cast<float>(bg.clock->center.y));
						hand.setSize(size);
					};
					const auto minute = timeInfo->tm_sec / 60.f + timeInfo->tm_min;
					drawHand(bg.clock->hour, (minute / 60.f + timeInfo->tm_hour) * M_PI * 2 / 12);
					drawHand(bg.clock->minute, minute * M_PI * 2 / 60);
					drawHand(bg.clock->second, timeInfo->tm_sec * M_PI * 2 / 60);
				} else
					puts("Error");
				continue;
			}
			for (auto &machine : this->_machines) {
				SokuLib::Vector2i pos{
					static_cast<int>(this->_translate.x + (machine.pos.x - machine.skin.sprite.getSize().x / 2) * this->_zoom),
					static_cast<int>(this->_translate.y + (machine.pos.y - machine.skin.sprite.getSize().y) * this->_zoom)
				};

				machine.mutex.lock();
				machine.skin.sprite.setPosition(pos);
				machine.skin.sprite.rect.left = machine.skinAnimation * machine.skin.sprite.rect.width;

				auto s = machine.skin.sprite.getSize();

				machine.skin.sprite.setSize((s * this->_zoom).to<unsigned>());
				if (isRectVisible(pos.x, pos.y, machine.skin.sprite.getSize().x, machine.skin.sprite.getSize().y, 16)) {
					const bool plain = simpleBackground && bg.simpleBackground.texture.hasTexture() &&
						machine.skin.plainTexture.hasTexture() &&
						machine.skin.plainTexture.getSize() == machine.skin.sprite.texture.getSize();
					if (plain) machine.skin.sprite.texture.swap(machine.skin.plainTexture);
					drawRooftopProp(machine.skin.sprite, static_cast<float>(machine.pos.y));
					if (plain) machine.skin.sprite.texture.swap(machine.skin.plainTexture);
				}
				machine.skin.sprite.setSize(s);

				pos += machine.skin.animationOffsets * this->_zoom;
				machine.currentAnim->sprite.setPosition(pos);
				if (machine.currentAnim->tilePerLine) {
					machine.currentAnim->sprite.rect.left = machine.animation % machine.currentAnim->tilePerLine * machine.currentAnim->size.x;
					machine.currentAnim->sprite.rect.top = machine.animation / machine.currentAnim->tilePerLine * machine.currentAnim->size.y;
				}

				auto s2 = machine.currentAnim->sprite.getSize();

				machine.currentAnim->sprite.setSize((s2 * this->_zoom).to<unsigned>());
				if (isRectVisible(pos.x, pos.y, machine.currentAnim->sprite.getSize().x, machine.currentAnim->sprite.getSize().y, 16))
					drawRooftopProp(machine.currentAnim->sprite, static_cast<float>(machine.pos.y));
				machine.currentAnim->sprite.setSize(s2);

				machine.mutex.unlock();
			}
			if (_board.available && _board.image.texture.hasTexture()) {
				const int size = static_cast<int>(104 * _zoom);
				const int x = static_cast<int>(_translate.x + _board.pos.x * _zoom) - size / 2;
				const int y = static_cast<int>(_translate.y + _board.pos.y * _zoom) - size;
				if (isRectVisible(x, y, size, size, 3)) {
					_board.image.setSize({static_cast<unsigned>(size), static_cast<unsigned>(size)});
					if (_board.unread)
						drawUnreadNoticeRim(_board.image, x, y, static_cast<int>(3 * _zoom + 0.5f));
					_board.image.setPosition({x, y});
					drawRooftopProp(_board.image, static_cast<float>(_board.pos.y));
				}
			}
			for (auto &elevator : this->_elevators) {
				if (elevator.links.hidden)
					continue;

				SokuLib::Vector2i pos{
					static_cast<int>(this->_translate.x + (elevator.pos.x - elevator.skin.cage.width / 2) * this->_zoom),
					static_cast<int>(this->_translate.y + (elevator.pos.y - elevator.skin.cage.height) * this->_zoom )
				};
				if (!isRectVisible(
					pos.x,
					pos.y,
					static_cast<int>(elevator.skin.cage.width * this->_zoom),
					static_cast<int>(elevator.skin.cage.height * this->_zoom),
					96
				))
					continue;

				elevator.skin.sprite.rect = elevator.skin.cage;
				elevator.skin.sprite.setPosition(pos);
				elevator.skin.sprite.setSize({
					static_cast<unsigned>(elevator.skin.cage.width * this->_zoom),
					static_cast<unsigned>(elevator.skin.cage.height * this->_zoom)
				});
				elevator.skin.sprite.rect.left += elevator.skinAnimation * elevator.skin.sprite.rect.width;
				drawRooftopProp(elevator.skin.sprite, static_cast<float>(elevator.pos.y));

				if (elevator.links.noIndicator)
					continue;

				auto posBase = pos;

				posBase.x += (elevator.skin.cage.width / 2) * this->_zoom;
				posBase.y -= (elevator.skin.indicator.height / 2 + 8) * this->_zoom;
				pos = posBase;
				pos.x -= (elevator.skin.indicator.width / 2) * this->_zoom;
				pos.y -= (elevator.skin.indicator.height / 2) * this->_zoom;
				elevator.skin.sprite.rect = elevator.skin.indicator;
				elevator.skin.sprite.setPosition(pos);
				elevator.skin.sprite.setSize({
					static_cast<unsigned>(elevator.skin.sprite.rect.width * this->_zoom),
					static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
				});
				elevator.skin.sprite.draw();

				pos = posBase;
				pos.y -= (elevator.skin.arrow.height / 2) * this->_zoom;
				if (elevator.links.upLink && elevator.links.downLink) {
					pos.x -= (elevator.skin.arrow.width + 2) * this->_zoom;
					elevator.skin.sprite.rect = elevator.skin.arrow;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(elevator.skin.sprite.rect.width * this->_zoom),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					elevator.skin.sprite.draw();

					pos.x += (elevator.skin.arrow.width + 4) * this->_zoom;
					elevator.skin.sprite.rect.left += elevator.skin.arrow.width;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(elevator.skin.sprite.rect.width * this->_zoom),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					elevator.skin.sprite.draw();
				} else if (elevator.links.upLink || elevator.links.downLink) {
					pos.x -= (elevator.skin.arrow.width / 2) * this->_zoom;
					elevator.skin.sprite.rect = elevator.skin.arrow;
					if (elevator.links.upLink)
						elevator.skin.sprite.rect.left += elevator.skin.arrow.width;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(elevator.skin.sprite.rect.width * this->_zoom),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					elevator.skin.sprite.draw();
				}
			}
			for (auto &player : this->_playersCopy) {
				if (this->_playersInsideElevator.find(player.id) == this->_playersInsideElevator.end())
					continue;
				if (player.player.avatar < lobbyData->avatars.size()) {
					auto &avatar = lobbyData->avatars[player.player.avatar];
					auto elevatorScale = this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1;
					int visibleWidth = static_cast<int>(avatar.sprite.texture.getSize().x / avatar.nbAnimations * avatar.scale / elevatorScale * this->_zoom);
					int visibleHeight = static_cast<int>(avatar.sprite.texture.getSize().y / 2 * avatar.scale / elevatorScale * this->_zoom);
					int visibleX = static_cast<int>(this->_translate.x + player.pos.x * this->_zoom - visibleWidth / 2);
					int visibleY = static_cast<int>(this->_translate.y + player.pos.y * this->_zoom - visibleHeight);

					if (!isRectVisible(visibleX, visibleY, visibleWidth, visibleHeight, 16))
						continue;

					avatar.sprite.tint = SokuLib::Color::White;
					avatar.sprite.rect.width = avatar.sprite.texture.getSize().x / avatar.nbAnimations;
					avatar.sprite.rect.height = avatar.sprite.texture.getSize().y / 2;
					avatar.sprite.setSize({
						static_cast<unsigned int>(avatar.sprite.rect.width * avatar.scale / (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1)),
						static_cast<unsigned int>(avatar.sprite.rect.height * avatar.scale / (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1))
					});
					avatar.sprite.setPosition({
						static_cast<int>(player.pos.x - avatar.sprite.getSize().x / 2),
						static_cast<int>(player.pos.y - avatar.sprite.getSize().y)
					});
					avatar.sprite.rect.top = avatar.sprite.rect.height * player.animation;
					avatar.sprite.rect.left = player.currentAnimation * avatar.sprite.rect.width;
					if (this->_elevatorCtr >= 15) {
						SokuLib::Vector2i pos{
							static_cast<int>(this->_currentElevator->pos.x - this->_currentElevator->skin.cage.width / 2),
							static_cast<int>(this->_currentElevator->pos.y - this->_currentElevator->skin.cage.height)
						};
						SokuLib::Vector2i size{
							static_cast<int>((this->_currentElevator->skin.doorLeft.width + this->_currentElevator->skin.doorRight.width)),
							static_cast<int>(min(this->_currentElevator->skin.doorLeft.height, this->_currentElevator->skin.doorRight.height))
						};
						auto oldPos = avatar.sprite.getPosition();
						auto oldSize = avatar.sprite.getSize();
						auto newPos = avatar.sprite.getPosition();
						auto newSize = avatar.sprite.getSize();
						bool changed = false;

						pos += this->_currentElevator->skin.doorOffset;
						if (avatar.sprite.getPosition().x < pos.x) {
							newPos.x = pos.x;
							avatar.sprite.rect.left += (pos.x - oldPos.x) * (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1) / avatar.scale;
							newSize.x -= pos.x - oldPos.x;
							changed = true;
						}
						if (avatar.sprite.getPosition().y < pos.y) {
							newPos.y = pos.y;
							avatar.sprite.rect.top += (pos.y - oldPos.y) * (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1) / avatar.scale;
							newSize.y -= pos.y - oldPos.y;
							changed = true;
						}
						if (newSize.x > size.x) {
							newSize.x = size.x;
							changed = true;
						}
						if (newSize.y > size.y) {
							newSize.y = size.y;
							changed = true;
						}
						if (changed) {
							avatar.sprite.setPosition(newPos);
							avatar.sprite.setSize(newSize);
							avatar.sprite.rect.width = newSize.x * (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1) / avatar.scale;
							avatar.sprite.rect.height = newSize.y * (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1) / avatar.scale;
						}
					}
					avatar.sprite.setMirroring(false, false);

					avatar.sprite.setSize((avatar.sprite.getSize() * this->_zoom).to<unsigned>());
					avatar.sprite.setPosition(((avatar.sprite.getPosition() * this->_zoom) + this->_translate).to<int>());
				#ifdef _DEBUG
					extern bool debug;
					if (debug) {
						rect.setSize(avatar.sprite.getSize());
						rect.setPosition(avatar.sprite.getPosition());
						rect.draw();
					}
				#endif
					drawRooftopAvatar(avatar.sprite,float(player.pos.x),float(player.pos.y));
					avatar.sprite.rect.width = avatar.sprite.texture.getSize().x / avatar.nbAnimations;
					avatar.sprite.rect.height = avatar.sprite.texture.getSize().y / 2;
					avatar.sprite.setSize({
						static_cast<unsigned int>(avatar.sprite.rect.width * avatar.scale / (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1)),
						static_cast<unsigned int>(avatar.sprite.rect.height * avatar.scale / (this->_elevatorCtr / ELEVEATOR_CTR_DIVIDER + 1))
					});
					avatar.sprite.setPosition({
						static_cast<int>(player.pos.x - avatar.sprite.getSize().x / 2),
						static_cast<int>(player.pos.y - avatar.sprite.getSize().y)
					});
				} else {
					int visibleX = static_cast<int>(this->_translate.x + (player.pos.x - 32) * this->_zoom);
					int visibleY = static_cast<int>(this->_translate.y + (player.pos.y + 64) * this->_zoom);
					if (!isRectVisible(visibleX, visibleY, static_cast<int>(64 * this->_zoom), static_cast<int>(64 * this->_zoom), 16))
						continue;
					rect2.setSize({static_cast<unsigned int>(64 * this->_zoom), static_cast<unsigned int>(64 * this->_zoom)});
					rect2.setPosition({
						static_cast<int>(this->_translate.x + (player.pos.x - 32) * this->_zoom),
						static_cast<int>(this->_translate.y + (player.pos.y + 64) * this->_zoom)
					});
					rect2.draw();
				}
			}
			for (auto &elevator : this->_elevators) {
				if (elevator.links.hidden)
					continue;
				if (elevator.animation >= 30)
					continue;

				SokuLib::Vector2i pos{
					static_cast<int>(this->_translate.x + (elevator.pos.x - elevator.skin.cage.width / 2) * this->_zoom),
					static_cast<int>(this->_translate.y + (elevator.pos.y - elevator.skin.cage.height) * this->_zoom)
				};
				if (!isRectVisible(
					pos.x,
					pos.y,
					static_cast<int>(elevator.skin.cage.width * this->_zoom),
					static_cast<int>(elevator.skin.cage.height * this->_zoom),
					32
				))
					continue;

				if (elevator.skin.anim == LobbyData::DOOR_OPEN_SLIDE) {
					pos += elevator.skin.doorOffset * this->_zoom;
					elevator.skin.sprite.rect = elevator.skin.doorLeft;
					elevator.skin.sprite.rect.width = elevator.skin.sprite.rect.width * (30 - elevator.animation) / 30;
					elevator.skin.sprite.rect.left += elevator.skin.doorRight.width - elevator.skin.sprite.rect.width;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(elevator.skin.sprite.rect.width * this->_zoom),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					drawRooftopProp(elevator.skin.sprite, static_cast<float>(elevator.pos.y));

					pos.x += elevator.skin.doorLeft.width * this->_zoom;
					elevator.skin.sprite.rect = elevator.skin.doorRight;
					elevator.skin.sprite.rect.width = elevator.skin.sprite.rect.width * (30 - elevator.animation) / 30;
					pos.x += (elevator.skin.doorRight.width - elevator.skin.sprite.rect.width) * this->_zoom;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(std::ceil(elevator.skin.sprite.rect.width * this->_zoom)),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					drawRooftopProp(elevator.skin.sprite, static_cast<float>(elevator.pos.y));
				} else if (elevator.skin.anim == LobbyData::DOOR_OPEN_ROTATE) {
					float angle = M_PI_2 * elevator.animation / 30;

					pos += elevator.skin.doorOffset * this->_zoom;
					elevator.skin.sprite.rect = elevator.skin.doorLeft;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(elevator.skin.sprite.rect.width * cos(angle) * this->_zoom),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					drawRooftopProp(elevator.skin.sprite, static_cast<float>(elevator.pos.y));

					pos.x += (elevator.skin.doorLeft.width + elevator.skin.doorRight.width - elevator.skin.doorLeft.width * cos(angle)) * this->_zoom;
					elevator.skin.sprite.rect = elevator.skin.doorRight;
					elevator.skin.sprite.setPosition(pos);
					elevator.skin.sprite.setSize({
						static_cast<unsigned>(std::ceil(elevator.skin.sprite.rect.width * cos(angle) * this->_zoom)),
						static_cast<unsigned>(elevator.skin.sprite.rect.height * this->_zoom)
					});
					drawRooftopProp(elevator.skin.sprite, static_cast<float>(elevator.pos.y));
				}
			}

			for (auto &player : this->_playersCopy) {
				if (this->_playersInsideElevator.find(player.id) != this->_playersInsideElevator.end())
					continue;
				if (player.player.avatar < lobbyData->avatars.size()) {
					auto &avatar = lobbyData->avatars[player.player.avatar];
					int visibleWidth = static_cast<int>(avatar.sprite.texture.getSize().x / avatar.nbAnimations * avatar.scale * this->_zoom);
					int visibleHeight = static_cast<int>(avatar.sprite.texture.getSize().y / 2 * avatar.scale * this->_zoom);
					int visibleX = static_cast<int>(this->_translate.x + player.pos.x * this->_zoom - visibleWidth / 2);
					int visibleY = static_cast<int>(this->_translate.y + player.pos.y * this->_zoom - visibleHeight);

					if (!isRectVisible(visibleX, visibleY, visibleWidth, visibleHeight, 16))
						continue;

					avatar.sprite.tint = SokuLib::Color::White;
					avatar.sprite.rect.width = avatar.sprite.texture.getSize().x / avatar.nbAnimations;
					avatar.sprite.rect.height = avatar.sprite.texture.getSize().y / 2;
					avatar.sprite.setSize({
						static_cast<unsigned int>(avatar.sprite.rect.width * avatar.scale * this->_zoom),
						static_cast<unsigned int>(avatar.sprite.rect.height * avatar.scale * this->_zoom)
					});
					avatar.sprite.setPosition({
						static_cast<int>(this->_translate.x + player.pos.x * this->_zoom - avatar.sprite.getSize().x / 2),
						static_cast<int>(this->_translate.y + player.pos.y * this->_zoom - avatar.sprite.getSize().y)
					});
					avatar.sprite.rect.top = avatar.sprite.rect.height * player.animation;
					avatar.sprite.rect.left = player.currentAnimation * avatar.sprite.rect.width;
					avatar.sprite.setMirroring((player.dir & 0b10000) == 0, false);
				#ifdef _DEBUG
					extern bool debug;
					if (debug) {
						rect.setSize(avatar.sprite.getSize());
						rect.setPosition(avatar.sprite.getPosition());
						rect.draw();
					}
				#endif
					drawRooftopAvatar(avatar.sprite,float(player.pos.x),float(player.pos.y));
					if (validClientBattleStatus(player.battleStatus) && player.battleStatus != Lobbies::BATTLE_STATUS_IDLE) {
						auto &status = this->_battleStatus[player.battleStatus - 1];

						status.setSize((status.texture.getSize() * this->_zoom).to<unsigned>());
						status.setPosition({
							static_cast<int>(this->_translate.x + player.pos.x * this->_zoom - status.getSize().x / 2),
							static_cast<int>(this->_translate.y + player.pos.y * this->_zoom - avatar.sprite.getSize().y - status.getSize().y)
						});
						status.draw();
					}
				} else {
					int visibleX = static_cast<int>(this->_translate.x + (player.pos.x - 32) * this->_zoom);
					int visibleY = static_cast<int>(this->_translate.y + (player.pos.y - 64) * this->_zoom);
					if (!isRectVisible(visibleX, visibleY, static_cast<int>(64 * this->_zoom), static_cast<int>(64 * this->_zoom), 16))
						continue;
					rect2.setSize({static_cast<unsigned int>(64 * this->_zoom), static_cast<unsigned int>(64 * this->_zoom)});
					rect2.setPosition({
						static_cast<int>(this->_translate.x + (player.pos.x - 64 / 2) * this->_zoom),
						static_cast<int>(this->_translate.y + (player.pos.y - 64) * this->_zoom)
					});
					rect2.draw();
				}
			}
		}

		{
		ClientPerformance::Scope namesPerformance(ClientPerformance::Stage::NameRender);
		struct NamePlacement {
			float minX;
			float maxX;
			float y;
		};
		constexpr int firstNameRow = -2;
		constexpr int lastNameRow = 25;
		static thread_local std::array<std::vector<NamePlacement>, lastNameRow - firstNameRow + 1> nameRows;

		for (auto &row : nameRows)
			row.clear();

		RelativeRatings::Rating nameMarkerOwnRating;
		const auto nameMarkerMe = this->_connection->getMe();
		const bool showNameMarkers = relativeRatingsEnabled && relativeRatingMarkers && lobbyData && nameMarkerMe &&
			lobbyData->relativeRatings().lookup(nameMarkerMe->name, nameMarkerOwnRating);

		for (auto &player : this->_playersCopy) {
			auto playerData = this->_extraPlayerData.find(player.id);
			if (playerData == this->_extraPlayerData.end())
				continue;
			auto &name = playerData->second.name;
			int nameMarker = 0;
			bool hasNameMarker = false;
			if (showNameMarkers && player.id != nameMarkerMe->id) {
				RelativeRatings::Rating rating;
				if (lobbyData->relativeRatings().lookup(player.name, rating)) {
					hasNameMarker = true;
					const auto difference = rating.value - nameMarkerOwnRating.value;
					const auto magnitude = std::abs(difference);
					const int arrows = magnitude <= 100 ? 0 : magnitude >= 300 ? 3 : magnitude > 200 ? 2 : 1;
					nameMarker = difference < 0 ? arrows : -arrows;
				}
			}
			// Reserve the same left-side space for stacked arrows and the equal sign.
			const int leftPadding = hasNameMarker ? 14 : 0;
			NetworkStatus network{};
			bool hasNetwork=false;
			{
				std::lock_guard<std::mutex> lock(_networkMutex);
				const auto metric=_networkStatuses.find(player.id);
				if(metric!=_networkStatuses.end()) {network=metric->second;hasNetwork=true;}
			}
			const int rightPadding = hasNetwork ? 20 : 0;
			auto minPos = this->_translate.x + player.pos.x * this->_zoom - name.getSize().x / 2.f - leftPadding;
			auto maxPos = this->_translate.x + player.pos.x * this->_zoom + name.getSize().x / 2.f + rightPadding;
			auto posY = this->_translate.y + (player.pos.y - 120) * this->_zoom;
			if (!isRectVisible(
				static_cast<int>(minPos),
				static_cast<int>(posY),
				static_cast<int>(name.getSize().x) + leftPadding + rightPadding,
				static_cast<int>(name.getSize().y),
				16
			))
				continue;
			bool conflict = false;
			bool visible = true;

			do {
				conflict = false;
				auto row = static_cast<int>(std::floor(posY / 20.f));
				for (
					int nearbyRow = max(firstNameRow, row - 1);
					nearbyRow <= min(lastNameRow, row + 1) && !conflict;
					nearbyRow++
				) {
					for (const auto &old : nameRows[nearbyRow - firstNameRow]) {
						if (old.maxX < minPos || old.minX > maxPos || old.y <= posY - 20 || old.y >= posY + 20)
							continue;
						conflict = true;
						posY -= 20;
						break;
					}
				}
				if (posY + name.getSize().y < 0)
					visible = false;
			} while (conflict && visible);
			if (!visible)
				continue;

			name.setPosition({
				static_cast<int>(minPos) + leftPadding,
				static_cast<int>(posY)
			});
			auto row = std::clamp(static_cast<int>(std::floor(posY / 20.f)), firstNameRow, lastNameRow);
			nameRows[row - firstNameRow].push_back({minPos, maxPos, posY});
			const auto originalTint = name.tint;
			const auto markerColor = nameMarker == 0 ? SokuLib::Color{145, 205, 242, 255} :
				nameMarker > 0 ? SokuLib::Color{143, 224, 173, 255} : SokuLib::Color{242, 145, 153, 255};
			if (hasNameMarker)
				name.tint = markerColor;
			name.draw();
			name.tint = originalTint;
			if (hasNetwork) {
				const auto color = network.grade == 1 ? SokuLib::Color{38, 126, 78, 255} :
					network.grade == 2 ? SokuLib::Color{155, 103, 15, 255} : SokuLib::Color{180, 53, 56, 255};
				const float x = static_cast<int>(maxPos) - rightPadding + 3 - 0.5f;
				const float bottom = static_cast<int>(posY) + (static_cast<int>(name.getSize().y) + 9) / 2 - 0.5f;
				const unsigned active = 4 - network.grade;
				SokuLib::textureMgr.setTexture(0, 0);
				const auto quad = [](float left, float top, float right, float bottom, SokuLib::Color fill) {
					const SokuLib::DrawUtils::Vertex vertices[] = {
						{left, top, 0, 1, fill, 0, 0}, {right, top, 0, 1, fill, 0, 0},
						{right, bottom, 0, 1, fill, 0, 0}, {left, bottom, 0, 1, fill, 0, 0}
					};
					SokuLib::pd3dDev->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, vertices, sizeof(*vertices));
				};
				quad(x-2, bottom-11, x+15, bottom+2, {99, 90, 94, 180});
				quad(x-1, bottom-10, x+14, bottom+1, {246, 239, 225, 168});
				for (unsigned i = 0; i < 3; ++i) {
					const float left = x + i * 5;
					quad(left, bottom-(5+i*2), left+3, bottom,
						i < active ? color : SokuLib::Color{185, 181, 175, 255});
				}
			}
			if (hasNameMarker) {
				const int arrowCount = std::abs(nameMarker);
				const int iconHeight = arrowCount ? 7 + (arrowCount - 1) * 3 : 6;
				const int top = static_cast<int>(posY) + (std::max)(0, (static_cast<int>(name.getSize().y) - iconHeight) / 2);
				auto segment = [](int x, int y, unsigned width, unsigned height, SokuLib::Color fill) {
					// Screen-space quads avoid RectangleShape's asymmetric corner offsets,
					// which distort very small symbols into slanted bars.
					const float left = x - 0.5f, right = left + width;
					const float top = y - 0.5f, bottom = top + height;
					SokuLib::DrawUtils::Vertex vertices[] = {
						{left, top, 0, 1, fill, 0, 0}, {right, top, 0, 1, fill, 0, 0},
						{right, bottom, 0, 1, fill, 0, 0}, {left, bottom, 0, 1, fill, 0, 0}
					};
					SokuLib::textureMgr.setTexture(0, 0);
					SokuLib::pd3dDev->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, vertices, sizeof(*vertices));
				};
				const int x = static_cast<int>(minPos) + 2;
				const auto outline = SokuLib::Color{12, 18, 25, 255};
				if (!arrowCount) {
					for (int bar = 0; bar < 2; ++bar) {
						segment(x - 1, top + bar * 4 - 1, 11, 3, outline);
						segment(x, top + bar * 4, 9, 1, markerColor);
					}
				} else for (int arrow = 0; arrow < arrowCount; ++arrow) {
					// Stagger complete stemmed arrows instead of rank-like chevrons.
					// Each additional arrow overlaps slightly, within a fixed nine-pixel width.
					const int arrowX = x + (3 - arrowCount) + arrow * 2;
					const int arrowTop = top + arrow * 3;
					for (int pass = 0; pass < 2; ++pass)
						for (int line = 0; line < 7; ++line) {
							const int headRow = nameMarker > 0 ? 6 - line : line;
							const int width = headRow < 3 ? 1 + headRow * 2 : 1;
							const int left = arrowX + (5 - width) / 2;
							if (!pass)
								segment(left - 1, arrowTop + line - 1, width + 2, 3, outline);
							else
								segment(left, arrowTop + line, width, 1, markerColor);
						}
				}
			}
		}
		}
		{
		ClientPerformance::Scope bubblesPerformance(ClientPerformance::Stage::BubbleRender);
		this->_renderTextBubbles(this->_playersById);
		this->_renderEmoteBubbles(this->_playersById);
		}
		this->_renderRelativeRatings();
		this->_translate = oldTranslate;
		this->_zoom = elevatorZoom;
		if (!this->_hostlist)
			this->renderChat();
		_renderBoardPanel();
		this->_renderShortcuts();
	} catch (std::exception &e) {
		MessageBoxA(
			SokuLib::window,
			(
				"Error rendering in game lobby. You have been kicked from the lobby.\n"
				"Please, report this error.\n"
				"\n"
				"Error:\n" +
				std::string(e.what())
			).c_str(),
			"SokuLobby error",
			MB_ICONERROR
		);
	}
	return 0;
}

void InLobbyMenu::_updateNetworkSignal()
{
    const auto now=std::chrono::steady_clock::now();
    if (!_networkRequested) {
        _networkRequested=true;
        Lobbies::PacketMessage cap{0,0,LobbyNetwork::Capability};
        _connection->send(&cap,sizeof(cap));

    }
    if (now<_nextNetworkReport) return;
    _nextNetworkReport=now+std::chrono::seconds(5);
    {
        std::lock_guard<std::mutex> lock(_networkMutex);
        for(auto it=_networkStatuses.begin();it!=_networkStatuses.end();) {
            if(now-it->second.seen>std::chrono::seconds(15)) it=_networkStatuses.erase(it);
            else ++it;
        }
    }

}

void InLobbyMenu::_updateRelativeRatingTarget()
{
	// Track the physical key state even while a text box/modal blocks controls. Otherwise
	// a key held through the modal closing looks like a fresh press on the next frame.
	const bool f8Down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
	const bool f10Down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
	const bool f8Pressed = (f8Down && !this->_relativeRatingF8WasDown && !this->_shortcuts.visible)
		|| this->_shortcutRatingNext;
	const bool f10Pressed = (f10Down && !this->_relativeRatingF10WasDown && !this->_shortcuts.visible)
		|| this->_shortcutRatingToggle;
	this->_shortcutRatingNext = this->_shortcutRatingToggle = false;
	this->_relativeRatingF8WasDown = f8Down;
	this->_relativeRatingF10WasDown = f10Down;
	const bool controlsAllowed = !this->_editingText && !this->_emotePickerOpen && !this->_quickMessageMenuOpen &&
		!inputBoxShown && GetForegroundWindow() == SokuLib::window;
	if (this->_relativeRatingLastConfiguredMode != relativeRatingMode) {
		this->_relativeRatingLastConfiguredMode = relativeRatingMode;
		this->_relativeRatingF8Override = false;
		if (relativeRatingMode != 0)
			this->_relativeRatingTarget = UINT32_MAX;
	}
	int displayMode = static_cast<int>(relativeRatingMode);
	bool restoredFromHotkeyOff = false;
	if (controlsAllowed && f10Pressed && relativeRatingsEnabled && lobbyData && this->_connection->isInit()) {
		const unsigned nextMode = relativeRatingMode == 2 ? 0u : 2u;
		if (IniConfig::writeLobbyUnsigned(profilePath, L"RelativeRatingMode", nextMode)) {
			relativeRatingMode = nextMode;
			this->_relativeRatingLastConfiguredMode = nextMode;
			displayMode = static_cast<int>(nextMode);
			restoredFromHotkeyOff = nextMode == 0;
			this->_relativeRatingF8Override = false;
			this->_relativeRatingTarget = UINT32_MAX;
			this->_relativeRatingCandidate = UINT32_MAX;
		} else {
			this->_addMessageToList(0xFF8080, 0, chineseLanguage ?
				"无法保存等级分卡片设置，请检查配置文件是否可写。" :
				"Could not save rating card settings. Check that the config file is writable.");
		}
	}

	if (!relativeRatingsEnabled || !lobbyData || !this->_connection->isInit()) {
		this->_relativeRatingTarget = UINT32_MAX;
		this->_relativeRatingCandidate = UINT32_MAX;
		this->_relativeRatingF8Override = false;
		this->_relativeRatingPositionInitialized = false;
		this->_relativeRatingCards.clear();
		return;
	}
	auto me = this->_connection->getMe();
	if (!me) {
		this->_relativeRatingTarget = UINT32_MAX;
		this->_relativeRatingCandidate = UINT32_MAX;
		this->_relativeRatingF8Override = false;
		this->_relativeRatingPositionInitialized = false;
		return;
	}
	const bool moved = this->_relativeRatingPositionInitialized &&
		(me->pos.x != this->_relativeRatingLastPosition.x || me->pos.y != this->_relativeRatingLastPosition.y);
	this->_relativeRatingLastPosition = me->pos;
	this->_relativeRatingPositionInitialized = true;
	if (moved && this->_relativeRatingF8Override) {
		this->_relativeRatingF8Override = false;
		this->_relativeRatingCandidate = UINT32_MAX;
	}
	if (controlsAllowed && f8Pressed && displayMode == 0) {
		std::vector<std::pair<std::uint64_t, uint32_t>> nearby;
		for (const auto &player : this->_playersCopy) {
			if (!player.id || player.id == me->id)
				continue;
			const auto dx = static_cast<std::int64_t>(player.pos.x) - me->pos.x;
			const auto dy = static_cast<std::int64_t>(player.pos.y) - me->pos.y;
			const auto distance = static_cast<std::uint64_t>(dx * dx + dy * dy);
			if (distance <= 450u * 450u)
				nearby.emplace_back(distance, player.id);
		}
		std::sort(nearby.begin(), nearby.end());
		if (!nearby.empty()) {
			auto selected = std::find_if(nearby.begin(), nearby.end(), [this](const auto &entry) { return entry.second == this->_relativeRatingTarget; });
			this->_relativeRatingTarget = selected == nearby.end() || ++selected == nearby.end() ? nearby.front().second : selected->second;
			this->_relativeRatingF8Override = true;
			this->_relativeRatingCandidate = UINT32_MAX;
		}
	}
	if (displayMode == 2) {
		this->_relativeRatingCandidate = UINT32_MAX;
		return;
	}
	if (displayMode != 0 || this->_relativeRatingF8Override) {
		if (this->_relativeRatingTarget != UINT32_MAX) {
			const auto target = std::find_if(this->_playersCopy.begin(), this->_playersCopy.end(), [this](const auto &player) {
				return player.id == this->_relativeRatingTarget;
			});
			if (!me || target == this->_playersCopy.end())
				this->_relativeRatingTarget = UINT32_MAX;
			else {
				const auto dx = static_cast<std::int64_t>(target->pos.x) - me->pos.x;
				const auto dy = static_cast<std::int64_t>(target->pos.y) - me->pos.y;
				if (static_cast<std::uint64_t>(dx * dx + dy * dy) > 450u * 450u) {
					this->_relativeRatingTarget = UINT32_MAX;
					this->_relativeRatingF8Override = false;
				}
			}
		}
		return;
	}
	bool targetNearby = false;
	std::uint64_t bestDistance = 450u * 450u + 1;
	uint32_t closest = UINT32_MAX;
	for (const auto &player : this->_playersCopy) {
		if (!player.id || player.id == me->id)
			continue;
		const auto dx = static_cast<std::int64_t>(player.pos.x) - me->pos.x;
		const auto dy = static_cast<std::int64_t>(player.pos.y) - me->pos.y;
		const auto distance = static_cast<std::uint64_t>(dx * dx + dy * dy);
		if (player.id == this->_relativeRatingTarget && distance <= 450u * 450u)
			targetNearby = true;
		if (distance <= 450u * 450u && distance < bestDistance) {
			bestDistance = distance;
			closest = player.id;
		}
	}
	// Debounce acquiring a new target, never dropping one that left range.
	if (!targetNearby)
		this->_relativeRatingTarget = UINT32_MAX;
	if (restoredFromHotkeyOff && closest != UINT32_MAX) {
		this->_relativeRatingTarget = closest;
		this->_relativeRatingCandidate = UINT32_MAX;
		return;
	}
	if (closest == UINT32_MAX) {
		this->_relativeRatingTarget = UINT32_MAX;
		this->_relativeRatingCandidate = UINT32_MAX;
	} else if (closest == this->_relativeRatingTarget) {
		this->_relativeRatingCandidate = UINT32_MAX;
	} else if (closest != this->_relativeRatingCandidate) {
		this->_relativeRatingCandidate = closest;
		this->_relativeRatingCandidateSince = std::chrono::steady_clock::now();
	} else if (std::chrono::steady_clock::now() - this->_relativeRatingCandidateSince >= std::chrono::milliseconds(300)) {
		this->_relativeRatingTarget = closest;
		this->_relativeRatingCandidate = UINT32_MAX;
	}
}

void InLobbyMenu::_renderRelativeRatings()
{
	ClientPerformance::Scope performance(ClientPerformance::Stage::RatingCards);
	if (!relativeRatingsEnabled || !lobbyData)
		return;
	const auto me = this->_connection->getMe();
	if (!me)
		return;
	auto portraitFor = [&](const std::string &code) -> SokuLib::DrawUtils::Sprite * {
		// Bare character aliases map to assets/emotes/normal, just as in the spectator list.
		const auto found = lobbyData->emotesByName.find(code);
		return found == lobbyData->emotesByName.end() ? nullptr : &found->second->sprite;
	};
	const bool wideView = defaultWideView || this->_freeCamera;
	auto makeLines = [&](const Player &player, bool own, bool rated, const RelativeRatings::Rating &rating) {
		std::vector<std::wstring> lines;
		const auto playerName = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(ClientNames::displayName(player.name));
		lines.push_back(playerName);
		if (!rated) {
			lines.push_back(RatingRequests::text(lobbyData->relativeRatings().requestStatus(player.name), chineseLanguage));
			return lines;
		}
		wchar_t score[96];
		// Keep the API's raw RD in the cache; the displayed interval is +/-2 RD.
		if (!own && rating.winPercent)
			std::swprintf(score, 96, L"%.0f \u00B1%.0f  %.1f%%", rating.value, rating.deviation * 2.0, *rating.winPercent);
		else
			std::swprintf(score, 96, L"%.0f \u00B1%.0f", rating.value, rating.deviation * 2.0);
		lines.push_back(score);
		for (const auto &character : rating.characters) {
			wchar_t line[80];
			if (portraitFor(character.code))
				std::swprintf(line, 80, L"%.0f", character.rating);
			else
				std::swprintf(line, 80, L"%ls  %.0f", ratingCharacterName(character.code).c_str(), character.rating);
			lines.push_back(line);
			if (wideView && !own) break;
		}
		return lines;
	};
	auto drawCard = [&](uint32_t id, const Player &player, bool own, int anchorX, int anchorY,
		bool measureOnly = false, std::optional<SokuLib::Vector2i> position = std::nullopt) {
		const bool compact = wideView && !own;
		RelativeRatings::Rating styledRating;
		const bool rated = lobbyData->relativeRatings().lookup(player.name, styledRating);
		auto lines = makeLines(player, own, rated, styledRating);
		std::string fingerprint;
		for (const auto &line : lines) {
			fingerprint += convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(line);
			fingerprint.push_back('\n');
		}
		std::vector<std::wstring> counts(lines.size());
		if (rated && counts.size() > 1) {
			counts[1] = L"(" + std::to_wstring(styledRating.games) + L")";
			for (size_t i = 2; i < counts.size() && i - 2 < styledRating.characters.size(); ++i)
				counts[i] = L"(" + std::to_wstring(styledRating.characters[i - 2].games) + L")";
		}
		for (const auto &count : counts)
			fingerprint += "|" + convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(count);
		for (const auto &character : styledRating.characters)
			fingerprint += "\t" + character.code;
		auto scoreColor = [](double value) {
			if (value >= 2800) return SokuLib::Color{255, 112, 136, 255};
			if (value >= 2500) return SokuLib::Color{231, 148, 245, 255};
			if (value >= 2300) return SokuLib::Color{255, 208, 113, 255};
			if (value >= 2000) return SokuLib::Color{139, 215, 255, 255};
			if (value >= 1800) return SokuLib::Color{167, 230, 155, 255};
			return SokuLib::Color{197, 207, 221, 255};
		};
		const auto accent = rated ? scoreColor(styledRating.value) : SokuLib::Color{142, 156, 173, 255};
		auto &card = this->_relativeRatingCards[id];
		if (card.content != fingerprint) {
			card.content = std::move(fingerprint);
			card.lines.clear();
			card.lines.resize(lines.size());
			card.gameCounts.clear();
			card.gameCounts.resize(lines.size());
			for (unsigned lineIndex = 0; lineIndex < lines.size(); ++lineIndex) {
				const auto &line = lines[lineIndex];
				SokuLib::DrawUtils::Sprite text;
				SokuLib::Vector2i textSize;
				int textureId = 0;
				auto &font = lobbyData->getFont(lineIndex == 1 && rated ? 14 : 12);
				const auto shadow = font.description.shadow;
				const auto offsetX = font.description.offsetX;
				// Some glyphs extend left of their advance origin. Keep their pixels
				// inside the texture rather than clipping them at its left edge.
				constexpr int horizontalPadding = 4;
				font.description.offsetX = offsetX + horizontalPadding;
				const bool sharp = std::all_of(line.begin(), line.end(), [](wchar_t chr) { return chr < 0x80; });
				if (!sharp)
					font.description.shadow = 0;
				bool created = createTextTexture(textureId, line.c_str(), font, {300, 22}, &textSize, sharp);
				font.description.shadow = shadow;
				font.description.offsetX = offsetX;
				if (!created)
					continue;
				textSize.x = (std::min)(300, textSize.x + horizontalPadding * 2);
				text.texture.setHandle(textureId, {300, 22});
				text.setSize(textSize.to<unsigned>());
				text.rect = {0, 0, textSize.x, textSize.y};
				card.lines[lineIndex] = std::move(text);
				if (!counts[lineIndex].empty()) {
					auto &countFont = lobbyData->getFont(11);
					int countTexture = 0;
					SokuLib::Vector2i countSize;
					if (createTextTexture(countTexture, counts[lineIndex].c_str(), countFont, {80, 22}, &countSize, true)) {
						auto &count = card.gameCounts[lineIndex];
						count.texture.setHandle(countTexture, {80, 22});
						count.setSize(countSize.to<unsigned>());
						count.rect = {0, 0, countSize.x, countSize.y};
					}
				}
			}
		}
		const int characterCount = rated ? (std::max)(0, static_cast<int>(card.lines.size()) - 2) : 0;
		const int characterRows = (characterCount + 1) / 2;
		const int height = compact ? (characterCount ? 54 : 36) : characterRows ? 52 + characterRows * 20 : 48;
		int width = compact ? 76 : 100;
		int columnWidths[2] = {0, 0};
		for (unsigned i = 0; i < card.lines.size(); ++i) {
			const int lineWidth = static_cast<int>(card.lines[i].getSize().x) +
				(card.gameCounts[i].texture.hasTexture() ? static_cast<int>(card.gameCounts[i].getSize().x) - 4 : 0);
			if (rated && i >= 2 && i - 2 < styledRating.characters.size()) {
				const int column = (i - 2) % 2;
				const int iconSpace = portraitFor(styledRating.characters[i - 2].code) ? 20 : 0;
				columnWidths[column] = (std::max)(columnWidths[column], lineWidth + iconSpace);
			} else
				width = (std::max)(width, lineWidth + 12);
		}
		if (characterCount)
			width = (std::max)(width, columnWidths[0] + columnWidths[1] + (characterCount > 1 ? 16 : 12));
		width = (std::min)(width, 320);
		if (measureOnly) return SokuLib::Vector2i{width, height};
		int x = own ? 8 : anchorX - width / 2 + relativeRatingOffsetX;
		int y = own ? 8 : anchorY - height - 52 + relativeRatingOffsetY;
		if (!own && relativeRatingPosition == 1)
			y = anchorY - height / 2 + relativeRatingOffsetY;
		else if (!own && relativeRatingPosition == 2) {
			x = anchorX + 40 + relativeRatingOffsetX;
			y = anchorY - height / 2 + relativeRatingOffsetY;
			if (x + width > 636)
				x = anchorX - width - 40 + relativeRatingOffsetX;
		}
		x = (std::clamp)(x, 4, 636 - width);
		y = (std::clamp)(y, 4, 476 - height);
		if (position) { x = position->x; y = position->y; }
		auto rectangle = [](int left, int top, unsigned width, unsigned height, SokuLib::Color fill, SokuLib::Color border) {
			SokuLib::DrawUtils::RectangleShape shape;
			shape.setPosition({left, top});
			shape.setSize({width, height});
			shape.setFillColor(fill);
			shape.setBorderColor(border);
			shape.draw();
		};
		rectangle(x + 3, y + 4, width, height, {3, 8, 15, 90}, {0, 0, 0, 0});
		SokuLib::DrawUtils::RectangleShape panel;
		panel.setPosition({x, y});
		panel.setSize({static_cast<unsigned>(width), static_cast<unsigned>(height)});
		panel.setFillColor(SokuLib::Color{17, 27, 42, 224});
		panel.setBorderColor(SokuLib::Color{105, 142, 165, 125});
		panel.draw();
		rectangle(x + 1, y + 1, width - 2, compact ? 16 : 21, {32, 49, 68, 205}, {0, 0, 0, 0});
		if (characterRows)
			rectangle(x + 8, y + (compact ? 34 : 46), width - 16, 1, {110, 145, 167, 75}, {0, 0, 0, 0});
		SokuLib::DrawUtils::RectangleShape stripe;
		stripe.setPosition({x, y});
		stripe.setSize({2, compact ? 17u : 22u});
		stripe.setFillColor(accent);
		stripe.setBorderColor(accent);
		stripe.draw();
		for (unsigned i = 0; i < card.lines.size(); ++i) {
			card.lines[i].tint = i == 0 ? SokuLib::Color{159, 219, 255, 255} :
				!rated ? SokuLib::Color{180, 196, 212, 255} : i == 1 ? accent :
				i - 2 < styledRating.characters.size() ? scoreColor(styledRating.characters[i - 2].rating) : accent;
			const int rowY = compact ? (i == 0 ? 2 : i == 1 ? 17 : 36) :
				i == 0 ? 4 : i == 1 ? 25 : 51 + static_cast<int>((i - 2) / 2) * 20;
			const int columnX = rated && i >= 2 && (i - 2) % 2 ? columnWidths[0] + 4 : 0;
			auto portrait = i >= 2 && rated && i - 2 < styledRating.characters.size()
				? portraitFor(styledRating.characters[i - 2].code) : nullptr;
			if (portrait) {
				const auto oldRect = portrait->rect;
				const auto oldTint = portrait->tint;
				const auto oldSize = portrait->getSize();
				const auto oldPosition = portrait->getPosition();
				const auto textureSize = portrait->texture.getSize();
				portrait->rect = {0, 0, static_cast<int>(textureSize.x), static_cast<int>(textureSize.y)};
				portrait->tint = SokuLib::Color::White;
				portrait->setSize({16, 16});
				portrait->setPosition({x + 8 + columnX, y + rowY - 1});
				portrait->draw();
				portrait->rect = oldRect;
				portrait->tint = oldTint;
				portrait->setSize(oldSize);
				portrait->setPosition(oldPosition);
			}
			card.lines[i].setPosition({x + columnX + (portrait ? 26 : 6), y + rowY});
			card.lines[i].draw();
			if (card.gameCounts[i].texture.hasTexture()) {
				auto &count = card.gameCounts[i];
				count.tint = SokuLib::Color{180, 196, 212, 255};
				count.setPosition({x + columnX + (portrait ? 26 : 6) + static_cast<int>(card.lines[i].getSize().x) - 4,
					y + rowY + (i == 1 ? 3 : 1)});
				count.draw();
			}
		}
		return SokuLib::Vector2i{width, height};
	};
	for (const auto &player : this->_playersCopy) {
		if (player.id == me->id && relativeRatingShowOwn)
			drawCard(player.id, player, true, 0, 0);
	}
	if (this->_freeCamera || relativeRatingMode == 2) return;
	const auto primary = this->_playersById.find(this->_relativeRatingTarget);
	if (primary == this->_playersById.end() || !primary->second || primary->second->id == me->id) return;
	const auto &player = *primary->second;
	const int anchorX = static_cast<int>(this->_translate.x + player.pos.x * this->_zoom);
	constexpr int wideRatingOffsetY = 32;
	const int anchorY = static_cast<int>(this->_translate.y + player.pos.y * this->_zoom) +
		(wideView ? wideRatingOffsetY : 0);
	const auto secondId = NearbyRatingCards::secondTarget(this->_playersCopy, me->id, me->pos.x, me->pos.y,
		player.id, relativeRatingMode != 0 || this->_relativeRatingF8Override);
	const auto secondary = this->_playersById.find(secondId);
	if (secondary == this->_playersById.end() || !secondary->second) {
		drawCard(player.id, player, false, anchorX, anchorY);
		return;
	}
	// Measure both cards first, then clamp the complete stack as one group so
	// the second card cannot slide up over the first near the screen bottom.
	const auto firstSize = drawCard(player.id, player, false, anchorX, anchorY, true);
	const auto &secondPlayer = *secondary->second;
	const auto secondSize = drawCard(secondPlayer.id, secondPlayer, false, anchorX, anchorY, true);
	const auto layout = NearbyRatingCards::stackPosition({firstSize.x, firstSize.y}, {secondSize.x, secondSize.y},
		anchorX, anchorY, relativeRatingPosition, relativeRatingOffsetX, relativeRatingOffsetY);
	drawCard(player.id, player, false, anchorX, anchorY, false, SokuLib::Vector2i{layout.x, layout.y});
	drawCard(secondPlayer.id, secondPlayer, false, anchorX, anchorY, false, SokuLib::Vector2i{layout.x, layout.secondY});
}

void InLobbyMenu::_unhook()
{
	if (!_callbacksInstalled) return;
	_swapCallbacks();
	_callbacksInstalled = false;
}

void InLobbyMenu::_swapCallbacks()
{
	std::lock_guard<std::mutex> functionMutexGuard(this->_connection->functionMutex);
	this->_connection->onConnectRequest.swap(this->onConnectRequest);
	this->_connection->onError.swap(this->onError);
	this->_connection->onImpMsg.swap(this->onImpMsg);
	this->_connection->onMsg.swap(this->onMsg);
	this->_connection->onHostRequest.swap(this->onHostRequest);
	this->_connection->onConnect.swap(this->onConnect);
	this->_connection->onPlayerJoin.swap(this->onPlayerJoin);
	this->_connection->onPlayerLeave.swap(this->onPlayerLeave);
	this->_connection->onArcadeEngage.swap(this->onArcadeEngage);
	this->_connection->onArcadeLeave.swap(this->onArcadeLeave);
	this->_connection->onDisconnect.swap(this->onDisconnect);
}

void InLobbyMenu::_addMessageToList(unsigned int channel, unsigned player, const std::string &msg,
	std::optional<unsigned> colorOverride, bool autoPopup, bool opponentMessage)
{
	const auto isBattleOrCharacterSelect = [](unsigned scene) {
		return scene == SokuLib::SCENE_BATTLECL ||
			scene == SokuLib::SCENE_BATTLESV ||
			scene == SokuLib::SCENE_SELECTCL ||
			scene == SokuLib::SCENE_SELECTSV;
	};
	const bool inMatch = isBattleOrCharacterSelect(SokuLib::sceneId) ||
		isBattleOrCharacterSelect(SokuLib::newSceneId);

	if (inMatch) {
		// Keep the popup visible across the select-to-battle transition.
		if (autoPopup && opponentMessage) {
			this->_battleOpponentChatPopup.store(true, std::memory_order_relaxed);
			this->_chatTimer = 900;
		}
	} else if (channel == 0xFF0000) {
		this->_errorChatPopup.store(true, std::memory_order_relaxed);
		this->_chatTimer = 900;
	} else if (autoPopup)
		this->_chatTimer = 900;
	std::lock_guard<std::mutex> lock(this->_chatMessagesMutex);
	this->_chatMessages.emplace_front();
	this->_chatMessages.front().preserveScrollAnchor = this->_chatScrolledAwayFromBottom.load(std::memory_order_relaxed);
	this->_chatMessages.front().lazy_message.emplace(channel, player, msg, colorOverride);
}

void InLobbyMenu::_queuePlayerName(unsigned player, const std::string &name)
{
	std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
	if (this->_pendingPlayerNames.find(player) == this->_pendingPlayerNames.end())
		this->_pendingPlayerNameOrder.push(player);
	this->_pendingPlayerNames[player] = name;
}

void InLobbyMenu::_queuePlayerRemoval(unsigned player)
{
	std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
	this->_pendingPlayerRemovals.insert(player);
	this->_pendingPlayerNames.erase(player);
	this->_pendingTextBubbles.erase(player);
}

void InLobbyMenu::_buildPlayerName(unsigned player, const std::string &name)
{
	constexpr int horizontalPadding = 2;
	constexpr SokuLib::Vector2i textureSize{200, 24};
	SokuLib::Vector2i size;
	int texId = 0;
	std::wstring decoded;

	try {
		decoded = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(ClientNames::displayName(name));
	} catch (...) {
		return;
	}
	auto &font = lobbyData->getFont(16);
	auto originalOffsetX = font.description.offsetX;
	auto originalOffsetY = font.description.offsetY;

	font.description.offsetX = originalOffsetX + horizontalPadding;
	font.description.offsetY = originalOffsetY + 1;
	auto created = createTextTexture(texId, decoded.c_str(), font, textureSize, &size, false, true);
	font.description.offsetX = originalOffsetX;
	font.description.offsetY = originalOffsetY;
	if (!created) {
		puts("Error creating player name texture");
		return;
	}
	size.x = (std::min)(textureSize.x, size.x + horizontalPadding * 2);
	size.y = (std::min)(textureSize.y, size.y + 2);
	auto &sprite = this->_extraPlayerData[player].name;
	sprite.texture.setHandle(texId, textureSize.to<unsigned>());
	sprite.setSize(size.to<unsigned>());
	sprite.rect.width = size.x;
	sprite.rect.height = size.y;
}

void InLobbyMenu::_samplePerformance() noexcept
{
#ifdef SOKU_CLIENT_PERFORMANCE
	static uint64_t last = 0;
	if (!ClientPerformance::snapshotDue(last)) return;
	ClientPerformance::Scope performance(ClientPerformance::Stage::Snapshot);
	try {
		using G = ClientPerformance::Gauge;
		ClientPerformance::gauge(G::Players, _playersCopy.size());
		ClientPerformance::gauge(G::NameTextures, _extraPlayerData.size());
		ClientPerformance::gauge(G::TextBubbles, _playerTextBubbles.size());
		ClientPerformance::gauge(G::RatingCards, _relativeRatingCards.size());
		ClientPerformance::gauge(G::RetiredHostlists, _retiredHostlists.size());
		size_t textures = 0;
		for (const auto &card : _relativeRatingCards) {
			textures += card.second.lines.size();
			for (const auto &count : card.second.gameCounts)
				if (count.texture.hasTexture()) ++textures;
		}
		ClientPerformance::gauge(G::RatingTextures, textures);
		{
			std::lock_guard<std::mutex> lock(_chatMessagesMutex);
			ClientPerformance::gauge(G::ChatMessages, _chatMessages.size());
			size_t fragments = 0; for (const auto &message : _chatMessages) fragments += message.text.size();
			ClientPerformance::gauge(G::ChatFragments, fragments);
		}
		{
			std::lock_guard<std::mutex> lock(_pendingTextureWorkMutex);
			ClientPerformance::gauge(G::PendingNames, _pendingPlayerNames.size());
			ClientPerformance::gauge(G::PendingBubbles, _pendingTextBubbles.size());
			ClientPerformance::gauge(G::PendingRemovals, _pendingPlayerRemovals.size());
			ClientPerformance::gauge(G::PendingNameQueue, _pendingPlayerNameOrder.size());
			ClientPerformance::gauge(G::PendingBubbleQueue, _pendingTextBubbleOrder.size());
		}
		{
			std::lock_guard<std::mutex> lock(_playerEmoteBubblesMutex);
			ClientPerformance::gauge(G::EmoteBubbles, _playerEmoteBubbles.size());
		}
	} catch (...) {}
#endif
}

void InLobbyMenu::_processPendingTextureWork()
{
	ClientPerformance::Scope performance(ClientPerformance::Stage::TextureWork);
	LobbyPreparationTimer preparationTimer{"player-name-and-bubble-preparation"};
	constexpr unsigned playerNamesPerFrame = 2;
	constexpr unsigned textBubblesPerFrame = 2;
	std::set<uint32_t> removals;
	std::vector<std::pair<uint32_t, std::string>> playerNames;
	struct TextBubbleWork {
		uint32_t player;
		std::string message;
		bool privateMessage;
		std::chrono::steady_clock::time_point receivedAt;
	};
	std::vector<TextBubbleWork> textBubbles;
	bool bubbleFirst = false;
	{
		std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
		// Alternating priority prevents a large join burst from starving bubbles.
		bubbleFirst = this->_preferTextBubbles && !this->_pendingTextBubbleOrder.empty();
		this->_preferTextBubbles = !this->_preferTextBubbles;
		removals.swap(this->_pendingPlayerRemovals);
	}
	if (!removals.empty()) {
		{
			std::lock_guard<std::mutex> lock(this->_playerEmoteBubblesMutex);
			for (auto player : removals)
				this->_playerEmoteBubbles.erase(player);
		}
		for (auto player : removals) {
			this->_playerTextBubbles.erase(player);
			this->_extraPlayerData.erase(player);
		}
	}
	// Leave the last millisecond for visible chat/menu text. Pop only work that
	// will actually be executed; deferred jobs retain their FIFO order.
	for (unsigned i = 0; !bubbleFirst && i < playerNamesPerFrame && this->_textureJobsRemaining &&
		std::chrono::steady_clock::now() < this->_textureDeadline - std::chrono::milliseconds(1);) {
		{
			std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
			if (this->_pendingPlayerNameOrder.empty()) break;
			auto player = this->_pendingPlayerNameOrder.front();
			this->_pendingPlayerNameOrder.pop();
			auto work = this->_pendingPlayerNames.find(player);
			if (work == this->_pendingPlayerNames.end())
				continue;
			playerNames.emplace_back(work->first, std::move(work->second));
			this->_pendingPlayerNames.erase(work);
			i++;
		}
		--this->_textureJobsRemaining;
		this->_buildPlayerName(playerNames.back().first, playerNames.back().second);
	}
	for (unsigned i = 0; i < textBubblesPerFrame && this->_textureJobsRemaining &&
		std::chrono::steady_clock::now() < this->_textureDeadline - std::chrono::milliseconds(1);) {
		{
			std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
			if (this->_pendingTextBubbleOrder.empty()) break;
			auto player = this->_pendingTextBubbleOrder.front();
			this->_pendingTextBubbleOrder.pop();
			auto work = this->_pendingTextBubbles.find(player);
			if (work == this->_pendingTextBubbles.end())
				continue;
			if (std::chrono::steady_clock::now() - work->second.receivedAt < TEXT_BUBBLE_LIFETIME)
				textBubbles.push_back({work->first, std::move(work->second.message), work->second.privateMessage, work->second.receivedAt});
			this->_pendingTextBubbles.erase(work);
			i++;
		}
		if (!textBubbles.empty()) {
			--this->_textureJobsRemaining;
			const auto &work = textBubbles.back();
			this->_buildTextBubble(work.player, work.message, work.privateMessage, work.receivedAt);
			textBubbles.clear();
		}
	}
}

void InLobbyMenu::_showEmoteBubble(unsigned player, const std::string &msg)
{
	if (player == 0)
		return;
	auto marker = msg.find('\x01');
	if (
		marker == std::string::npos || marker + 3 != msg.size() || marker < 3 ||
		msg.compare(marker - 3, 3, "]: ") != 0
	)
		return;
	auto low = static_cast<unsigned char>(msg[marker + 1]);
	auto high = static_cast<unsigned char>(msg[marker + 2]);
	if (!(low & 0x80) || !(high & 0x80))
		return;
	unsigned emoteId = (low & 0x7F) | ((high & 0x7F) << 7);
	if (emoteId == 0 || emoteId >= lobbyData->emotes.size())
		return;

	std::lock_guard<std::mutex> lock(this->_playerEmoteBubblesMutex);
	this->_playerEmoteBubbles[player] = {emoteId, std::chrono::steady_clock::now()};
}

void InLobbyMenu::_renderEmoteBubbles(const std::unordered_map<uint32_t, const Player *> &playersById)
{
	constexpr auto lifetime = std::chrono::milliseconds(10000);
	constexpr auto fadeIn = std::chrono::milliseconds(150);
	constexpr auto fadeOut = std::chrono::milliseconds(400);
	auto now = std::chrono::steady_clock::now();
	std::map<uint32_t, PlayerEmoteBubble> bubbles;
	{
		std::lock_guard<std::mutex> lock(this->_playerEmoteBubblesMutex);
		for (auto it = this->_playerEmoteBubbles.begin(); it != this->_playerEmoteBubbles.end();) {
			if (now - it->second.startedAt >= lifetime)
				it = this->_playerEmoteBubbles.erase(it);
			else {
				bubbles.emplace(*it);
				++it;
			}
		}
	}

	for (const auto &[playerId, bubble] : bubbles) {
		auto playerEntry = playersById.find(playerId);
		if (playerEntry == playersById.end() || bubble.emoteId >= lobbyData->emotes.size())
			continue;
		auto player = playerEntry->second;

		auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - bubble.startedAt);
		float opacity = 1.f;
		if (elapsed < fadeIn)
			opacity = static_cast<float>(elapsed.count()) / fadeIn.count();
		else if (elapsed > lifetime - fadeOut)
			opacity = static_cast<float>((lifetime - elapsed).count()) / fadeOut.count();
		unsigned char alpha = static_cast<unsigned char>(std::clamp(opacity, 0.f, 1.f) * 255);
		int avatarHeight = 64;
		if (player->player.avatar < lobbyData->avatars.size()) {
			auto &avatar = lobbyData->avatars[player->player.avatar];
			avatarHeight = static_cast<int>(avatar.sprite.texture.getSize().y / 2 * avatar.scale);
		}
		int x = static_cast<int>(this->_translate.x + player->pos.x * this->_zoom - 23);
		int floatOffset = static_cast<int>(std::round(std::sin(elapsed.count() * 2 * M_PI / 1600.f) * 3));
		int y = static_cast<int>(this->_translate.y + (player->pos.y - avatarHeight) * this->_zoom - 54 - floatOffset);
		x = std::clamp(x, 2, 592);
		y = std::clamp(y, 2, 426);

		SokuLib::DrawUtils::RectangleShape frame;
		SokuLib::DrawUtils::RectangleShape tail;
		frame.setPosition({x, y});
		frame.setSize({46, 46});
		frame.setBorderColor(SokuLib::Color{0x78, 0x80, 0x90, alpha});
		frame.setFillColor(SokuLib::Color{0xF0, 0xF2, 0xF5, static_cast<unsigned char>(alpha * 0.9f)});
		frame.draw();
		tail.setPosition({x + 20, y + 45});
		tail.setSize({6, 7});
		tail.setBorderColor(SokuLib::Color{0x78, 0x80, 0x90, alpha});
		tail.setFillColor(SokuLib::Color{0xF0, 0xF2, 0xF5, static_cast<unsigned char>(alpha * 0.9f)});
		tail.draw();

		auto &emote = lobbyData->emotes[bubble.emoteId];
		emote.sprite.rect.left = 0;
		emote.sprite.rect.top = 0;
		emote.sprite.rect.width = EMOTE_SIZE;
		emote.sprite.rect.height = EMOTE_SIZE;
		emote.sprite.setSize({EMOTE_SIZE, EMOTE_SIZE});
		emote.sprite.setPosition({x + 7, y + 7});
		emote.sprite.tint = SokuLib::Color{0xFF, 0xFF, 0xFF, alpha};
		emote.sprite.draw();
		// The sprite is shared with other UIs (the spectator hostlist draws the
		// same object as a character portrait), so leave it visible again.
		emote.sprite.tint = SokuLib::Color::White;
		emote.sprite.rect.width = emote.sprite.texture.getSize().x;
		emote.sprite.rect.height = emote.sprite.texture.getSize().y;
	}
}

void InLobbyMenu::_showTextBubble(unsigned player, const std::string &msg, bool privateMessage)
{
	if (!showTextBubbles || player == 0 || SokuLib::sceneId != SokuLib::SCENE_TITLE)
		return;
	std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
	if (this->_pendingTextBubbles.find(player) == this->_pendingTextBubbles.end())
		this->_pendingTextBubbleOrder.push(player);
	this->_pendingTextBubbles[player] = {msg, privateMessage, std::chrono::steady_clock::now()};
}

void InLobbyMenu::_buildTextBubble(unsigned player, const std::string &msg, bool privateMessage, std::chrono::steady_clock::time_point receivedAt)
{
	auto bodyStart = msg.find("]: ");
	if (bodyStart == std::string::npos)
		return;
	bodyStart += 3;
	std::string body;
	for (size_t i = bodyStart; i < msg.size();) {
		if (static_cast<unsigned char>(msg[i]) == 0x01 && i + 2 < msg.size()) {
			i += 3;
			continue;
		}
		body += msg[i++];
	}
	if (body.empty())
		return;

	std::wstring text;
	try {
		text = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(body);
	} catch (...) {
		return;
	}
	for (auto &c : text)
		if (c == L'\r' || c == L'\n' || c == L'\t')
			c = L' ';
	text.erase(text.begin(), std::find_if(text.begin(), text.end(), [](wchar_t c) { return !std::iswspace(c); }));
	text.erase(std::find_if(text.rbegin(), text.rend(), [](wchar_t c) { return !std::iswspace(c); }).base(), text.end());
	if (text.empty())
		return;

	constexpr int maxTextWidth = 260;
	auto &bubbleFont = this->_textBubbleFont;
	auto avoidSplitSurrogate = [](const std::wstring &value, size_t fit) {
		if (fit && fit < value.size() && value[fit - 1] >= 0xD800 && value[fit - 1] <= 0xDBFF)
			fit--;
		return fit;
	};
	std::wstring lines[2];
	auto fit = avoidSplitSurrogate(text, getTextFit(text.c_str(), bubbleFont, maxTextWidth, true));
	if (fit >= text.size())
		lines[0] = text;
	else {
		if (!fit)
			fit = text.size() >= 2 && text[0] >= 0xD800 && text[0] <= 0xDBFF && text[1] >= 0xDC00 && text[1] <= 0xDFFF ? 2 : 1;
		auto breakAt = text.find_last_of(L" \t", fit - 1);
		if (breakAt != std::wstring::npos && breakAt != 0)
			fit = breakAt;
		lines[0] = text.substr(0, fit);
		lines[1] = text.substr(fit);
		lines[1].erase(lines[1].begin(), std::find_if(lines[1].begin(), lines[1].end(), [](wchar_t c) { return !std::iswspace(c); }));
		auto secondFit = avoidSplitSurrogate(lines[1], getTextFit(lines[1].c_str(), bubbleFont, maxTextWidth, true));
		if (secondFit < lines[1].size()) {
			auto ellipsisWidth = getTextSize(L"...", bubbleFont, {maxTextWidth, 28}, true).x;
			secondFit = avoidSplitSurrogate(lines[1], getTextFit(lines[1].c_str(), bubbleFont, maxTextWidth - ellipsisWidth, true));
			lines[1].resize(secondFit);
			lines[1] += L"...";
		}
	}

	unsigned lineCount = lines[1].empty() ? 1 : 2;
	SokuLib::Vector2i textSizes[2]{};
	int textureIds[2]{};
	for (unsigned i = 0; i < lineCount; i++) {
		if (!createTextTexture(textureIds[i], lines[i].c_str(), bubbleFont, {maxTextWidth, 28}, &textSizes[i], true)) {
			for (unsigned j = 0; j < i; j++)
				SokuLib::textureMgr.remove(textureIds[j]);
			return;
		}
	}
	auto &bubble = this->_playerTextBubbles[player];
	for (unsigned i = lineCount; i < bubble.lineCount; i++)
		bubble.text[i].texture.destroy();
	for (unsigned i = 0; i < lineCount; i++) {
		bubble.text[i].texture.setHandle(textureIds[i], {maxTextWidth, 28});
		bubble.text[i].rect.left = 0;
		bubble.text[i].rect.top = 0;
		bubble.text[i].rect.width = textSizes[i].x;
		bubble.text[i].rect.height = textSizes[i].y;
		bubble.text[i].setSize(textSizes[i].to<unsigned>());
		bubble.textSize[i] = textSizes[i];
	}
	bubble.lineCount = lineCount;
	bubble.privateMessage = privateMessage;
	bubble.startedAt = receivedAt;
}

void InLobbyMenu::_clearTextBubbles()
{
	{
		std::lock_guard<std::mutex> lock(this->_pendingTextureWorkMutex);
		this->_pendingTextBubbles.clear();
		std::queue<uint32_t> empty;
		this->_pendingTextBubbleOrder.swap(empty);
	}
	this->_playerTextBubbles.clear();
}

void InLobbyMenu::_renderTextBubbles(const std::unordered_map<uint32_t, const Player *> &playersById)
{
	constexpr auto fadeIn = std::chrono::milliseconds(150);
	constexpr auto fadeOut = std::chrono::milliseconds(400);
	auto now = std::chrono::steady_clock::now();
	for (auto it = this->_playerTextBubbles.begin(); it != this->_playerTextBubbles.end();) {
		auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.startedAt);
		if (elapsed >= TEXT_BUBBLE_LIFETIME) {
			it = this->_playerTextBubbles.erase(it);
			continue;
		}
		auto playerEntry = playersById.find(it->first);
		if (playerEntry == playersById.end()) {
			++it;
			continue;
		}
		auto player = playerEntry->second;

		float opacity = 1.f;
		if (elapsed < fadeIn)
			opacity = static_cast<float>(elapsed.count()) / fadeIn.count();
		else if (elapsed > TEXT_BUBBLE_LIFETIME - fadeOut)
			opacity = static_cast<float>((TEXT_BUBBLE_LIFETIME - elapsed).count()) / fadeOut.count();
		unsigned char alpha = static_cast<unsigned char>(std::clamp(opacity, 0.f, 1.f) * 255);
		int avatarHeight = 64;
		if (player->player.avatar < lobbyData->avatars.size()) {
			auto &avatar = lobbyData->avatars[player->player.avatar];
			avatarHeight = static_cast<int>(avatar.sprite.texture.getSize().y / 2 * avatar.scale);
		}
		int textWidth = 0;
		for (unsigned i = 0; i < it->second.lineCount; i++)
			textWidth = max(textWidth, it->second.textSize[i].x);
		int bubbleWidth = std::clamp(textWidth + 18, 60, 278);
		int bubbleHeight = it->second.lineCount == 2 ? 58 : 38;
		int x = static_cast<int>(this->_translate.x + player->pos.x * this->_zoom - bubbleWidth / 2);
		int y = static_cast<int>(this->_translate.y + (player->pos.y - avatarHeight) * this->_zoom - bubbleHeight - 8);
		x = std::clamp(x, 2, 638 - bubbleWidth);
		y = std::clamp(y, 2, 471 - bubbleHeight);

		SokuLib::DrawUtils::RectangleShape frame;
		SokuLib::DrawUtils::RectangleShape tail;
		SokuLib::Color borderColor{0x78, 0x80, 0x90, alpha};
		SokuLib::Color fillColor{0xF0, 0xF2, 0xF5, static_cast<unsigned char>(alpha * 0.9f)};
		if (it->second.privateMessage) {
			borderColor = SokuLib::Color{
				static_cast<unsigned char>((opponentChatColor >> 16) & 0xFF),
				static_cast<unsigned char>((opponentChatColor >> 8) & 0xFF),
				static_cast<unsigned char>(opponentChatColor & 0xFF),
				alpha
			};
			fillColor = SokuLib::Color{
				static_cast<unsigned char>((borderColor.r + 0xFF * 3) / 4),
				static_cast<unsigned char>((borderColor.g + 0xFF * 3) / 4),
				static_cast<unsigned char>((borderColor.b + 0xFF * 3) / 4),
				static_cast<unsigned char>(alpha * 0.94f)
			};
		}
		frame.setPosition({x, y});
		frame.setSize({static_cast<unsigned>(bubbleWidth), static_cast<unsigned>(bubbleHeight)});
		frame.setBorderColor(borderColor);
		frame.setFillColor(fillColor);
		frame.draw();
		tail.setPosition({x + bubbleWidth / 2 - 3, y + bubbleHeight - 1});
		tail.setSize({6, 7});
		tail.setBorderColor(borderColor);
		tail.setFillColor(fillColor);
		tail.draw();

		for (unsigned i = 0; i < it->second.lineCount; i++) {
			it->second.text[i].tint = SokuLib::Color{0x20, 0x24, 0x2C, alpha};
			it->second.text[i].setPosition({x + 9, y + 6 + static_cast<int>(i) * 24});
			it->second.text[i].draw();
		}
		++it;
	}
}

void InLobbyMenu::_restoreRecentOpponent()
{
	auto now = std::chrono::steady_clock::now();
	std::optional<RecentOpponentSession> session;
	{
		std::lock_guard<std::mutex> sessionLock(recentOpponentSessionMutex);
		if (!recentOpponentSession || recentOpponentSession->lobbyIdentity != this->_lobbyIdentity)
			return;
		if (!recentOpponentSession->matchActive && now >= recentOpponentSession->expiresAt) {
			recentOpponentSession.reset();
			return;
		}
		session = recentOpponentSession;
	}
	std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
	this->_recentOpponent = RecentOpponent{
		session->playerId,
		session->playerName,
		session->machineId,
		session->matchActive,
		session->expiresAt
	};
}

void InLobbyMenu::_saveRecentOpponent(bool leavingLobby)
{
	if (this->_lobbyIdentity.empty())
		return;
	auto now = std::chrono::steady_clock::now();
	std::optional<RecentOpponent> opponent;
	{
		std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
		if (!this->_recentOpponent)
			return;
		if (leavingLobby && this->_recentOpponent->matchActive) {
			this->_recentOpponent->matchActive = false;
			this->_recentOpponent->expiresAt = now + std::chrono::minutes(5);
		}
		if (!this->_recentOpponent->matchActive && now >= this->_recentOpponent->expiresAt)
			return;
		opponent = this->_recentOpponent;
	}
	std::lock_guard<std::mutex> sessionLock(recentOpponentSessionMutex);
	recentOpponentSession = RecentOpponentSession{
		opponent->playerId,
		opponent->playerName,
		opponent->machineId,
		opponent->matchActive,
		opponent->expiresAt,
		this->_lobbyIdentity
	};
}

void InLobbyMenu::_restoreRecentPlayerSelections()
{
	std::lock_guard<std::mutex> sessionLock(recentPlayerSelectionsSessionMutex);
	if (!recentPlayerSelectionsSession || recentPlayerSelectionsSession->lobbyIdentity != this->_lobbyIdentity)
		return;
	this->_recentPlayerSelections.clear();
	for (const auto &[playerId, playerName] : recentPlayerSelectionsSession->selections) {
		if (playerName.empty())
			continue;
		this->_recentPlayerSelections.push_back({playerId, playerName});
		if (this->_recentPlayerSelections.size() == 3)
			break;
	}
}

void InLobbyMenu::_saveRecentPlayerSelections()
{
	if (this->_lobbyIdentity.empty())
		return;
	RecentPlayerSelectionsSession session;
	session.lobbyIdentity = this->_lobbyIdentity;
	for (const auto &entry : this->_recentPlayerSelections) {
		if (entry.playerName.empty())
			continue;
		session.selections.emplace_back(entry.playerId, entry.playerName);
		if (session.selections.size() == 3)
			break;
	}
	std::lock_guard<std::mutex> sessionLock(recentPlayerSelectionsSessionMutex);
	recentPlayerSelectionsSession = std::move(session);
}

void InLobbyMenu::_updateRecentOpponent()
{
	auto me = this->_connection->getMe();
	if (!me)
		return;
	const auto &players = this->_playersCopy;
	auto now = std::chrono::steady_clock::now();
	auto machineId = this->_currentMachine ? this->_currentMachine->id : me->machineId;
	std::unique_lock<std::mutex> lock(this->_recentOpponentMutex);

	if (this->_chatOpponent) {
		if (this->_chatOpponent->active && me->battleStatus != Lobbies::BATTLE_STATUS_PLAYING) {
			this->_chatOpponent->active = false;
			this->_chatOpponent->expiresAt = now + std::chrono::minutes(5);
		}
		if (!this->_chatOpponent->active && now >= this->_chatOpponent->expiresAt)
			this->_chatOpponent.reset();
	}

	if (this->_recentOpponent) {
		if (!this->_recentOpponent->matchActive) {
			if (me->battleStatus == Lobbies::BATTLE_STATUS_PLAYING) {
				auto opponent = std::find_if(players.begin(), players.end(), [me, machineId](const Player &p){
					return p.id != me->id && p.machineId == machineId && p.battleStatus == Lobbies::BATTLE_STATUS_PLAYING;
				});
				if (opponent != players.end()) {
					this->_recentOpponent = RecentOpponent{opponent->id, opponent->name, opponent->machineId};
					lock.unlock();
					this->_saveRecentOpponent();
					return;
				}
			}
			if (now >= this->_recentOpponent->expiresAt) {
				this->_recentOpponent.reset();
				lock.unlock();
				std::lock_guard<std::mutex> sessionLock(recentOpponentSessionMutex);
				if (recentOpponentSession && recentOpponentSession->lobbyIdentity == this->_lobbyIdentity)
					recentOpponentSession.reset();
			}
			return;
		}

		auto opponent = std::find_if(players.begin(), players.end(), [this](const Player &p){
			return p.name == this->_recentOpponent->playerName;
		});
		if (
			me->battleStatus != Lobbies::BATTLE_STATUS_PLAYING ||
			opponent == players.end() ||
			opponent->battleStatus != Lobbies::BATTLE_STATUS_PLAYING ||
			machineId != this->_recentOpponent->machineId ||
			opponent->machineId != this->_recentOpponent->machineId
		) {
			this->_recentOpponent->matchActive = false;
			this->_recentOpponent->expiresAt = now + std::chrono::minutes(5);
		}
		lock.unlock();
		this->_saveRecentOpponent();
		return;
	}

	if (me->battleStatus != Lobbies::BATTLE_STATUS_PLAYING)
		return;
	for (const auto &player : players) {
		if (
			player.id != me->id &&
			player.machineId == machineId &&
			player.battleStatus == Lobbies::BATTLE_STATUS_PLAYING
		) {
			this->_recentOpponent = RecentOpponent{player.id, player.name, player.machineId};
			lock.unlock();
			this->_saveRecentOpponent();
			return;
		}
	}
}

void InLobbyMenu::_logChatToFile(unsigned player, const std::string &msg)
{
	try {
		queueChatLog(std::filesystem::path(profileFolderPath) / "chatlog", msg);
	} catch (...) {
	}
}

void InLobbyMenu::onKeyPressed(unsigned chr)
{
	if (chr == 0x7F || chr < 32 || !this->_editingText || this->_battleChatAwaitRelease)
		return;
	std::unique_lock<std::mutex> textLock(this->_textMutex);
	if (this->_hasSelection())
		this->_deleteSelection();
	if (this->_lastPressed && this->_textTimer == 0) {
		std::basic_string<unsigned> s{&this->_lastPressed, &this->_lastPressed + 1};
		auto result = UTF16Encode(s);

		if (result.size() + this->_buffer.size() <= CHAT_CHARACTER_LIMIT) {
			this->_buffer.insert(this->_buffer.begin() + this->_textCursorPosIndex, result.begin(), result.end());
			this->_updateTextCursor(this->_textCursorPosIndex + result.size());
			this->textChanged |= 1;
			playSound(0x27);
		} else
			playSound(0x29);
	}
	this->_lastPressed = chr;
	this->_textTimer = 0;
	textLock.unlock();
}

void InLobbyMenu::onKeyReleased()
{
	std::unique_lock<std::mutex> textLock(this->_textMutex);
	if (this->_hasSelection())
		this->_deleteSelection();
	if (this->_lastPressed && this->_textTimer == 0) {
		std::basic_string<unsigned> s{&this->_lastPressed, &this->_lastPressed + 1};
		auto result = UTF16Encode(s);

		if (result.size() + this->_buffer.size() <= CHAT_CHARACTER_LIMIT) {
			this->_buffer.insert(this->_buffer.begin() + this->_textCursorPosIndex, result.begin(), result.end());
			this->_updateTextCursor(this->_textCursorPosIndex + result.size());
			playSound(0x27);
			this->textChanged |= 1;
		} else
			playSound(0x29);
	}
	this->_lastPressed = 0;
	this->_textTimer = 0;
	textLock.unlock();
}

// Some game-side hooks can violate the x86 Win32 calling convention.
#if defined(_MSC_VER) && defined(_M_IX86)
static __declspec(naked) SHORT WINAPI guardedChatKeyState(int)
{
	__asm {
		push ebx
		push esi
		push edi
		push ebp
		push dword ptr [esp + 20]
		call GetAsyncKeyState
		pop ebp
		pop edi
		pop esi
		pop ebx
		ret 4
	}
}
#else
static SHORT guardedChatKeyState(int key)
{
	return GetAsyncKeyState(key);
}
#endif

void InLobbyMenu::_inputBoxUpdate(bool blockChatInput)
{
	std::unique_lock<std::mutex> textLock(this->_textMutex, std::defer_lock);
	if (GetForegroundWindow() != SokuLib::window) {
		this->_battleChatHolding = false;
		this->_battleChatHintUntil = {};
		return;
	}
	std::lock_guard<std::mutex> lock_(this->keyTimersMutex);
	this->_processHotkeyEvents();
	bool openBattleChat = false;
	if (_board.open || (this->_shortcuts.visible && !this->_emotePickerOpen && !this->_quickMessageMenuOpen)) {
		memset(this->keysPressed, 0, sizeof(this->keysPressed));
		return;
	}
	if (blockChatInput && !this->_battleChatActive && this->_editingText) {
		this->_editingText = false;
		this->_clearSelection();
		this->_chatOffset = 0;
		this->_chatScrolledAwayFromBottom.store(false, std::memory_order_relaxed);
		this->_privateMessageCompletions.clear();
		this->_privateMessageCompletionTimer = 0;
		this->immComposition.clear();
		this->compositionCursor = 0;
		if (this->immCtx)
			ImmNotifyIME(this->immCtx, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
	}
	this->_battleChatActive = blockChatInput;
	{
		auto now = std::chrono::steady_clock::now();
		bool down = (guardedChatKeyState(chatKey) & 0x8000) != 0;
		if (this->_battleChatAwaitRelease) {
			// Do not turn the opening hold (including key repeat) into chat input.
			this->_battleChatAwaitRelease = down;
			memset(this->keysPressed, 0, sizeof(this->keysPressed));
			this->_lastPressed = 0;
			return;
		}
		if (!blockChatInput || this->_editingText || this->_emotePickerOpen || this->_quickMessageMenuOpen) {
			this->_battleChatHolding = false;
			this->_battleChatHintUntil = {};
		} else {
			if (down || this->keysPressed[chatKey])
				this->_battleChatHintUntil = now + std::chrono::seconds(2);
			if (down && !this->_battleChatHolding)
				this->_battleChatHoldStarted = now;
			this->_battleChatHolding = down;
			if ((battleChatHoldMs == 0 && (down || this->keysPressed[chatKey])) ||
				(down && now - this->_battleChatHoldStarted >= std::chrono::milliseconds(battleChatHoldMs))) {
				openBattleChat = true;
				this->_battleChatAwaitRelease = down;
				this->_battleChatHolding = false;
				this->_battleChatHintUntil = {};
			}
		}
	}
	if (this->_emotePickerOpen) {
		this->_updateEmotePicker();
		goto ret_reset_keysPressed;
	}
	if (this->_quickMessageMenuOpen) {
		this->_updateQuickMessageMenu();
		goto ret_reset_keysPressed;
	}
	bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
	if (this->keysPressed[VK_PRIOR]) {
		playSound(0x27);
		this->_chatOffset += SCROLL_AMOUNT;
		this->_chatScrolledAwayFromBottom.store(true, std::memory_order_relaxed);
			this->_chatTimer = max(this->_chatTimer.load(), 180);
	}
	if (this->keysPressed[VK_NEXT]) {
		if (this->_chatOffset < SCROLL_AMOUNT)
			this->_chatOffset = 0;
		else
			this->_chatOffset -= SCROLL_AMOUNT;
		this->_chatScrolledAwayFromBottom.store(this->_chatOffset != 0, std::memory_order_relaxed);
		this->_chatTimer = max(this->_chatTimer.load(), 180);
		playSound(0x27);
	}
	if (!this->_editingText) {
		if (openBattleChat || (!blockChatInput && this->keysPressed[chatKey])) {
			this->_editingText = true;
			this->_initInputBox();
			playSound(0x28);
		}
		goto ret_reset_keysPressed;
	}
	if (ctrlDown && this->keysPressed['C']) {
		this->_copySelectionToClipboard();
		playSound(0x27);
		goto ret_reset_keysPressed;
	}
	if (ctrlDown && this->keysPressed['V']) {
		this->_pasteFromClipboard();
		goto ret_reset_keysPressed;
	}
	if (this->keysPressed[VK_TAB] && this->immComposition.empty()) {
		this->_completePrivateMessageRecipient();
		goto ret_reset_keysPressed;
	}
	if (!this->_privateMessageCompletions.empty() && this->_privateMessageCompletionTimer) {
		if (this->keysPressed[VK_UP] || this->keysPressed[VK_DOWN]) {
			std::lock_guard<std::mutex> textLock(this->_textMutex);
			this->_commandTabCycleArmed = false;
			if (this->keysPressed[VK_UP])
				this->_privateMessageCompletionIndex = (this->_privateMessageCompletionIndex + this->_privateMessageCompletions.size() - 1) % this->_privateMessageCompletions.size();
			else
				this->_privateMessageCompletionIndex = (this->_privateMessageCompletionIndex + 1) % this->_privateMessageCompletions.size();
			constexpr unsigned visibleCompletions = 10;
			if (this->_privateMessageCompletionIndex < this->_privateMessageCompletionScroll)
				this->_privateMessageCompletionScroll = this->_privateMessageCompletionIndex;
			else if (this->_privateMessageCompletionIndex >= this->_privateMessageCompletionScroll + visibleCompletions)
				this->_privateMessageCompletionScroll = this->_privateMessageCompletionIndex - visibleCompletions + 1;
			this->_applyPrivateMessageCompletion();
			playSound(0x27);
			goto ret_reset_keysPressed;
		}
		if (this->keysPressed[VK_RETURN]) {
			{
				std::lock_guard<std::mutex> textLock(this->_textMutex);
				this->_commandTabCycleArmed = false;
				this->_rememberCurrentPlayerCompletion();
				this->_applyPrivateMessageCompletion();
			}
			this->_privateMessageCompletions.clear();
			this->_privateMessageCompletionTimer = 0;
			playSound(0x28);
			goto ret_reset_keysPressed;
		}
	}
	if (this->keysPressed[VK_UP]) {
		playSound(0x27);
		this->_chatOffset += SCROLL_AMOUNT;
		this->_chatScrolledAwayFromBottom.store(true, std::memory_order_relaxed);
		this->_chatTimer = max(this->_chatTimer.load(), 180);
		goto ret_reset_keysPressed;
	}
	if (this->keysPressed[VK_DOWN]) {
		if (this->_chatOffset < SCROLL_AMOUNT)
			this->_chatOffset = 0;
		else
			this->_chatOffset -= SCROLL_AMOUNT;
		this->_chatScrolledAwayFromBottom.store(this->_chatOffset != 0, std::memory_order_relaxed);
		this->_chatTimer = max(this->_chatTimer.load(), 180);
		playSound(0x27);
		goto ret_reset_keysPressed;
	}
	if (this->keysPressed[VK_RETURN]) {
		if (this->immComposition.empty()) {
			if (this->_buffer.size() != 1) {
				this->_sendMessage(std::wstring{this->_buffer.begin(), this->_buffer.end() - 1});
				playSound(0x28);
			} else
				playSound(0x29);
			this->_editingText = false;
			this->_clearSelection();
			this->_chatOffset = 0;
			this->_chatScrolledAwayFromBottom.store(false, std::memory_order_relaxed);
			if (blockChatInput) {
				// The configured chat key is Enter by default. Consume the same
				// physical press after sending so it cannot start another hold.
				this->_battleChatAwaitRelease = true;
				this->_battleChatHolding = false;
				this->_battleChatHintUntil = {};
			}
		}
		goto ret_reset_keysPressed;
	}
	textLock.lock();
	if (this->immComposition.empty()) {
		if (this->keysPressed[VK_HOME]) {
			playSound(0x27);
			this->_updateTextCursor(0);
			this->_clearSelection();
		}
		if (this->keysPressed[VK_END]) {
			playSound(0x27);
			this->_updateTextCursor(this->_buffer.size() - 1);
			this->_clearSelection();
		}
		if (this->keysPressed[VK_BACK]) {
			if (this->_deleteSelection()) {
				playSound(0x27);
			} else if (this->_textCursorPosIndex != 0) {
				size_t eraseStart = this->_textCursorPosIndex - 1;
				size_t eraseCount = 1;

				if (eraseStart && IS_LOW_SURROGATE(this->_buffer[eraseStart]) && IS_HIGH_SURROGATE(this->_buffer[eraseStart - 1])) {
					eraseStart--;
					eraseCount++;
				}
				this->_buffer.erase(eraseStart, eraseCount);
				this->_updateTextCursor(eraseStart);
				this->textChanged |= 1;
				playSound(0x27);
			}
		}
		if (this->keysPressed[VK_DELETE]) {
			if (this->_deleteSelection()) {
				playSound(0x27);
			} else if (this->_textCursorPosIndex < this->_buffer.size() - 1) {
				size_t eraseCount = 1;

				if (
					IS_HIGH_SURROGATE(this->_buffer[this->_textCursorPosIndex]) &&
					this->_textCursorPosIndex + 1 < this->_buffer.size() - 1 &&
					IS_LOW_SURROGATE(this->_buffer[this->_textCursorPosIndex + 1])
				)
					eraseCount++;
				this->_buffer.erase(this->_textCursorPosIndex, eraseCount);
				playSound(0x27);
				this->textChanged |= 1;
			}
		}
		if (this->keysPressed[VK_LEFT]) {
			if (this->_hasSelection()) {
				this->_updateTextCursor((std::min)(this->_selectionStart, this->_selectionEnd));
				this->_clearSelection();
				playSound(0x27);
			} else if (this->_textCursorPosIndex != 0) {
				size_t newPosition = this->_textCursorPosIndex - 1;

				if (newPosition && IS_LOW_SURROGATE(this->_buffer[newPosition]) && IS_HIGH_SURROGATE(this->_buffer[newPosition - 1]))
					newPosition--;
				this->_updateTextCursor(newPosition);
				playSound(0x27);
			}
		}
		if (this->keysPressed[VK_RIGHT]) {
			if (this->_hasSelection()) {
				this->_updateTextCursor((std::max)(this->_selectionStart, this->_selectionEnd));
				this->_clearSelection();
				playSound(0x27);
			} else if (this->_textCursorPosIndex != this->_buffer.size() - 1) {
				size_t newPosition = this->_textCursorPosIndex + 1;

				if (
					IS_HIGH_SURROGATE(this->_buffer[this->_textCursorPosIndex]) &&
					newPosition < this->_buffer.size() - 1 &&
					IS_LOW_SURROGATE(this->_buffer[newPosition])
				)
					newPosition++;
				this->_updateTextCursor(newPosition);
				playSound(0x27);
			}
		}
		if (this->_lastPressed) {
			this->_textTimer++;
			if (this->_textTimer == 1 || (this->_textTimer > 36 && this->_textTimer % 6 == 0)) {
				std::basic_string<unsigned> s{&this->_lastPressed, &this->_lastPressed + 1};
				auto result = UTF16Encode(s);

				if (this->_hasSelection())
					this->_deleteSelection();
				if (result.size() + this->_buffer.size() <= CHAT_CHARACTER_LIMIT) {
					this->_buffer.insert(this->_buffer.begin() + this->_textCursorPosIndex, result.begin(), result.end());
					this->_updateTextCursor(this->_textCursorPosIndex + result.size());
					playSound(0x27);
					this->textChanged |= 1;
				} else
					playSound(0x29);
			}
		}
	}
	if (this->textChanged) {
		this->_refreshPrivateMessageCompletions();
		this->_updateCompositionSprite();
	}
	textLock.unlock();
	ret_reset_keysPressed:
	memset(this->keysPressed, 0, sizeof(this->keysPressed));
}

bool InLobbyMenu::_canOpenShortcuts() const
{
	return this->_connection->isInit() && !this->_hostlist && this->_parent->choice == 0 &&
		(!messageBox || !messageBox->active) && !this->_lobbyExitRequested;
}

void InLobbyMenu::_syncShortcutPage()
{
	using LobbyShortcuts::Page;
	this->_emotePickerOpen = this->_shortcuts.visible && this->_shortcuts.currentPage() == Page::Emotes;
	this->_quickMessageMenuOpen = this->_shortcuts.visible && this->_shortcuts.currentPage() == Page::QuickMessages;
	this->_emotePickerNavigationHeld = false;
	if (this->_emotePickerOpen)
		this->_normalizeEmotePickerSelection();
	if (this->_shortcuts.visible && this->_shortcuts.currentPage() == Page::Options && this->_shortcutOptions)
		this->_shortcutOptions->refreshFromConfig();
	if (!this->_shortcuts.visible || this->_shortcuts.currentPage() != Page::Options)
		this->_shortcutOptionsBack = false;
}

void InLobbyMenu::captureShortcutInput(const SokuLib::KeyInput &input)
{
	std::lock_guard<std::mutex> lock(this->keyTimersMutex);
	this->_shortcutInput = input;
}

void InLobbyMenu::_updateShortcuts(bool acceptInput)
{
	using LobbyShortcuts::Page;
	if (GetForegroundWindow() != SokuLib::window)
		return;

	const auto page = this->_shortcuts.currentPage();
	bool up, down, left, right, accept;
	SokuLib::KeyInput panelInput{};
	{
		std::lock_guard<std::mutex> lock(this->keyTimersMutex);
		const auto input = this->_shortcutInput;
		const auto edge = [this](unsigned key, bool mapped) {
			const bool pressed = this->keysPressed[key];
			const bool down = (GetAsyncKeyState(key) & 0x8000) != 0 || mapped;
			const bool wasDown = this->_shortcutHeld[key];
			this->_shortcutHeld[key] = down;
			// Merge Windows and game keymap input before taking the edge.
			return !wasDown && (down || pressed);
		};
		up = edge(VK_UP, input.verticalAxis < 0);
		down = edge(VK_DOWN, input.verticalAxis > 0);
		left = edge(VK_LEFT, input.horizontalAxis < 0);
		right = edge(VK_RIGHT, input.horizontalAxis > 0);
		accept = edge(VK_RETURN, input.a != 0);
		const bool previous = edge(VK_PRIOR, input.changeCard != 0);
		const bool next = edge(VK_NEXT, input.spellcard != 0);
		const bool back = input.b != 0 && !this->_shortcutBackHeld;
		this->_shortcutBackHeld = input.b != 0;
		if (!this->_shortcuts.visible || !acceptInput)
			return;
		if (page == Page::Emotes || page == Page::QuickMessages) {
			this->keysPressed[VK_UP] = up;
			this->keysPressed[VK_DOWN] = down;
			this->keysPressed[VK_LEFT] = left;
			this->keysPressed[VK_RIGHT] = right;
			this->keysPressed[VK_RETURN] = accept;
			this->keysPressed[VK_PRIOR] = previous;
			this->keysPressed[VK_NEXT] = next;
			return;
		}
		panelInput.b = back ? 1 : 0;
		memset(this->keysPressed, 0, sizeof(this->keysPressed));
	}
	if (page == Page::Options) {
		std::array<std::wstring, 9> messagesBefore;
		const bool editingMessage = inputBoxShown;
		if (editingMessage)
			std::copy_n(quickMessages, messagesBefore.size(), messagesBefore.begin());
		const auto input = SokuLib::inputMgrs.input;
		if (up != down)
			panelInput.verticalAxis = up ? -1 : 1;
		if (left != right)
			panelInput.horizontalAxis = left ? -1 : 1;
		SokuLib::inputMgrs.input = panelInput;
		// Keyboard Escape is routed once by the lobby; an open text dialog
		// handles its own Escape/Enter release and must not also go up a page.
		const bool back = std::exchange(this->_shortcutOptionsBack, false);
		const bool keepOpen = this->_shortcutOptions->processInLobby(back, accept);
		SokuLib::inputMgrs.input = input;
		if (editingMessage && !std::equal(messagesBefore.begin(), messagesBefore.end(), quickMessages)) {
			for (auto &sprite : this->_quickMessageSprites)
				sprite.texture.destroy();
			this->_quickMessageSpritesReady = false;
		}
		if (!keepOpen) {
			this->_shortcuts.back();
			this->_syncShortcutPage();
		}
		return;
	}

	auto &selection = page == Page::Home ? this->_shortcutSelection : this->_shortcutActionSelection;
	constexpr unsigned pageCount = static_cast<unsigned>(Page::Count) - 1;
	const unsigned rows = page == Page::Home ? pageCount : page == Page::ChatPopup ? 3u : 2u;
	if (up != down) {
		selection = (selection + (up ? rows - 1 : 1)) % rows;
		playSound(0x27);
	}
	if (!accept)
		return;
	if (page == Page::Home) {
		const auto child = static_cast<Page>(selection + 1);
		this->_shortcutActionSelection = child == Page::ChatPopup ? static_cast<unsigned>(chatPopupMode) : 0u;
		if (child == Page::Options && !this->_shortcutOptions)
			this->_shortcutOptions = std::make_unique<OptionsMenu>(this->_menu);
		this->_shortcuts.enter(child);
		this->_syncShortcutPage();
	} else {
		if (page == Page::ChatPopup) {
			chatPopupMode = static_cast<ChatPopupMode>(selection);
			this->_chatPopupModeTimer = 180;
			if (chatPopupMode == CHAT_POPUP_NEVER) {
				this->_chatOffset = 0;
				this->_chatScrolledAwayFromBottom.store(false, std::memory_order_relaxed);
				this->_chatTimer = 0;
				this->_chatSeat.tint.a = 0;
			}
		} else if (page == Page::RatingCards) {
			if (selection == 0)
				this->_shortcutRatingNext = true;
			else
				this->_shortcutRatingToggle = true;
		}
		this->_shortcuts.hide();
		this->_syncShortcutPage();
	}
	playSound(0x28);
}

void InLobbyMenu::_renderShortcuts()
{
	using LobbyShortcuts::Page;
	if (!this->_shortcuts.visible)
		return;
	const auto page = this->_shortcuts.currentPage();
	if (page == Page::Options)
		this->_shortcutOptions->onRender();

	if (this->_shortcutLanguage != chineseLanguage) {
		this->_shortcutLanguage = chineseLanguage;
		for (auto &label : this->_shortcutLabels)
			label.texture.destroy();
	}
	const wchar_t *const english[] = {
		L"Lobby shortcuts", L"Emotes", L"Quick messages", L"Chat Popup Settings", L"Lobby options", L"Rating cards",
		L"All players", L"Battle players", L"Never",
		L"Cycle nearby player (F8)", L"Toggle nearby cards (F10)",
		L"F1: Hide / resume    Esc / B: Back    Enter / A: Select"
	};
	const wchar_t *const chinese[] = {
		L"大厅快捷菜单", L"表情", L"快捷发言", L"聊天弹出设置", L"大厅选项", L"等级分卡片",
		L"所有玩家", L"仅对战玩家", L"从不显示",
		L"切换附近玩家（F8）", L"开关附近卡片（F10）",
		L"F1：收起 / 恢复    Esc / 取消键：返回    Enter / 确认键：选择"
	};
	static_assert(std::size(english) == std::size(chinese));
	static_assert(std::size(english) == std::tuple_size<decltype(_shortcutLabels)>::value);
	const auto drawLabel = [&](unsigned index, int x, int y) {
		auto &label = this->_shortcutLabels[index];
		if (!label.texture.hasTexture()) {
			const auto text = (chineseLanguage ? chinese : english)[index];
			const SokuLib::Vector2i bounds{480, 24};
			SokuLib::Vector2i size;
			int texture = 0;
			if (!createTextTexture(texture, text, lobbyData->getFont(index == 11 ? 12 : 16), bounds, &size))
				return;
			label.texture.setHandle(texture, bounds.to<unsigned>());
			label.rect = {0, 0, size.x, size.y};
			label.setSize(size.to<unsigned>());
		}
		label.setPosition({x, y});
		label.draw();
	};
	if (page == Page::Options || page == Page::QuickMessages || page == Page::Emotes) {
		drawLabel(11, 132, 439);
		return;
	}

	const bool home = page == Page::Home;
	const unsigned rows = home ? static_cast<unsigned>(Page::Count) - 1 : page == Page::ChatPopup ? 3u : 2u;
	const unsigned selected = home ? this->_shortcutSelection : this->_shortcutActionSelection;
	const unsigned first = home ? 1u : page == Page::ChatPopup ? 6u : 9u;
	const int y = home ? 108 : 156;
	SokuLib::DrawUtils::RectangleShape panel;
	panel.setPosition({96, y});
	panel.setSize({448, 88 + rows * 29});
	panel.setBorderColor(SokuLib::Color{0x80, 0x98, 0xAC, 0xFF});
	panel.setFillColor(SokuLib::Color{0x10, 0x18, 0x28, 0xF4});
	panel.draw();
	drawLabel(static_cast<unsigned>(page), 114, y + 12);
	SokuLib::DrawUtils::RectangleShape highlight;
	highlight.setPosition({108, y + 44 + static_cast<int>(selected) * 29});
	highlight.setSize({424, 26});
	highlight.setFillColor(SokuLib::Color{0x45, 0x62, 0x88, 0xD8});
	highlight.draw();
	for (unsigned row = 0; row < rows; ++row)
		drawLabel(first + row, 120, y + 46 + static_cast<int>(row) * 29);
	drawLabel(11, 114, y + 55 + static_cast<int>(rows) * 29);
}

void InLobbyMenu::_processHotkeyEvents()
{
	bool handledShortcutBack = false;
	while (!this->_hotkeyEvents.empty()) {
		auto event = this->_hotkeyEvents.front();
		this->_hotkeyEvents.pop_front();
		if (!event.pressed)
			continue;

		if (_board.open) {
			if (event.key == VK_ESCAPE) {
				_consumeEscape(event);
				_board.open = false;
				_nextArcadeActionAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
				playSound(0x29);
			}
			continue;
		}
		if (event.key == VK_F1 || event.key == VK_F2) {
			const bool inLobby = SokuLib::sceneId == SokuLib::SCENE_TITLE &&
				SokuLib::newSceneId == SokuLib::SCENE_TITLE;
			if (this->_editingText || inputBoxShown ||
				(this->_shortcuts.visible && this->_shortcuts.currentPage() == LobbyShortcuts::Page::Options &&
				 this->_shortcutOptions && this->_shortcutOptions->hasActiveInput()))
				continue;
			if (!this->_shortcuts.visible && (inLobby ? !this->_canOpenShortcuts() : !this->_connection->isInit()))
				continue;
			if (event.key == VK_F2)
				this->_shortcuts.toggleQuick();
			else
				this->_shortcuts.toggle();
			this->_syncShortcutPage();
			memset(this->keysPressed, 0, sizeof(this->keysPressed));
			playSound(this->_shortcuts.visible ? 0x28 : 0x29);
			continue;
		}
		if (event.key != VK_ESCAPE)
			continue;
		if (handledShortcutBack || this->_shortcuts.visible) {
			this->_consumeEscape(event);
			if (handledShortcutBack)
				continue;
			handledShortcutBack = true;
			if (this->_shortcuts.currentPage() == LobbyShortcuts::Page::Options)
				this->_shortcutOptionsBack = true;
			else {
				this->_shortcuts.back();
				this->_syncShortcutPage();
				playSound(0x29);
			}
			memset(this->keysPressed, 0, sizeof(this->keysPressed));
			continue;
		}
		if (event.mapped) {
			// Outside the lobby shortcuts, retain the battle emote picker behavior.
			if (this->_emotePickerOpen) {
				this->_emotePickerOpen = false;
				playSound(0x29);
			}
			this->_consumeEscape(event);
			continue;
		}

		if (this->_emotePickerOpen) {
			this->_emotePickerOpen = false;
			this->_consumeEscape(event);
			playSound(0x29);
		} else if (this->_quickMessageMenuOpen) {
			this->_quickMessageMenuOpen = false;
			this->_consumeEscape(event);
			playSound(0x29);
		} else if (this->_editingText) {
			this->_editingText = false;
			this->_clearSelection();
			this->_consumeEscape(event);
			playSound(0x29);
		} else if (event.escapeOwner == EscapeOwner::MOD_UI) {
			if (this->_hostlist)
				this->_hostlistExitRequested = true;
			this->_consumeEscape(event);
		} else if (event.escapeOwner == EscapeOwner::LOBBY) {
			this->_consumeEscape(event);
			if (SokuLib::sceneId == SokuLib::SCENE_TITLE && SokuLib::newSceneId == SokuLib::SCENE_TITLE)
				this->_lobbyExitRequested = true;
		}
	}
}

void InLobbyMenu::_initEmotePickerOrder()
{
	this->_emotePickerOrder.clear();
	if (lobbyData->emotes.size() <= 1)
		return;
	this->_emotePickerOrder.reserve(lobbyData->emotes.size() - 1);
	for (unsigned i = 1; i < lobbyData->emotes.size(); i++)
		this->_emotePickerOrder.push_back(i);
	std::stable_sort(this->_emotePickerOrder.begin(), this->_emotePickerOrder.end(), [](unsigned leftId, unsigned rightId) {
		const auto &left = lobbyData->emotes[leftId].alias;
		const auto &right = lobbyData->emotes[rightId].alias;

		if (left.empty() != right.empty())
			return !left.empty();
		if (left.empty())
			return leftId < rightId;
		if (naturalAliasLess(left.front(), right.front()))
			return true;
		if (naturalAliasLess(right.front(), left.front()))
			return false;
		return leftId < rightId;
	});
}

void InLobbyMenu::_normalizeEmotePickerSelection()
{
	if (this->_emotePickerOrder.empty()) {
		this->_emotePickerSelection = 0;
		return;
	}
	if (this->_emotePickerSelection >= this->_emotePickerOrder.size())
		this->_emotePickerSelection = 0;
}

void InLobbyMenu::_updateEmotePicker()
{
	this->_normalizeEmotePickerSelection();
	if (this->_emotePickerOrder.empty())
		return;

	const unsigned first = 0;
	const unsigned last = static_cast<unsigned>(this->_emotePickerOrder.size() - 1);
	const unsigned pageStart = first + ((this->_emotePickerSelection - first) / EMOTE_PICKER_PAGE_SIZE) * EMOTE_PICKER_PAGE_SIZE;
	const unsigned pageEnd = min(last, pageStart + EMOTE_PICKER_PAGE_SIZE - 1);
	unsigned next = this->_emotePickerSelection;
	const bool keyboardNavigationDown =
		(GetAsyncKeyState(VK_LEFT) & 0x8000) ||
		(GetAsyncKeyState(VK_RIGHT) & 0x8000) ||
		(GetAsyncKeyState(VK_UP) & 0x8000) ||
		(GetAsyncKeyState(VK_DOWN) & 0x8000) ||
		(GetAsyncKeyState(VK_PRIOR) & 0x8000) ||
		(GetAsyncKeyState(VK_NEXT) & 0x8000);
	const bool acceptNavigation = this->_shortcuts.visible || !this->_emotePickerNavigationHeld;

	this->_emotePickerNavigationHeld = keyboardNavigationDown;
	if (acceptNavigation && this->keysPressed[VK_LEFT])
		next = next == pageStart ? pageEnd : next - 1;
	else if (acceptNavigation && this->keysPressed[VK_RIGHT])
		next = next == pageEnd ? pageStart : next + 1;
	else if (acceptNavigation && this->keysPressed[VK_UP]) {
		if (next >= first + EMOTE_PICKER_COLUMNS)
			next -= EMOTE_PICKER_COLUMNS;
		else
			next = min(last, first + ((last - first) / EMOTE_PICKER_PAGE_SIZE) * EMOTE_PICKER_PAGE_SIZE + (next - first));
	} else if (acceptNavigation && this->keysPressed[VK_DOWN]) {
		if (next + EMOTE_PICKER_COLUMNS <= last)
			next += EMOTE_PICKER_COLUMNS;
		else
			next = first + (next - first) % EMOTE_PICKER_COLUMNS;
	} else if (acceptNavigation && this->keysPressed[VK_PRIOR])
		next = pageStart == first ? first + ((last - first) / EMOTE_PICKER_PAGE_SIZE) * EMOTE_PICKER_PAGE_SIZE : pageStart - EMOTE_PICKER_PAGE_SIZE;
	else if (acceptNavigation && this->keysPressed[VK_NEXT])
		next = pageEnd == last ? first : pageStart + EMOTE_PICKER_PAGE_SIZE;

	if (next != this->_emotePickerSelection) {
		this->_emotePickerSelection = min(next, last);
		playSound(0x27);
	}
	if (this->keysPressed[VK_RETURN]) {
		auto &emote = lobbyData->emotes[this->_emotePickerOrder[this->_emotePickerSelection]];

		if (lobbyData->isLocked(emote))
			playSound(0x29);
		else {
			this->_sendEmote(emote);
			if (this->_shortcuts.visible) {
				this->_shortcuts.hide();
				this->_syncShortcutPage();
			} else
				this->_emotePickerOpen = false;
			playSound(0x28);
		}
	}
}

void InLobbyMenu::_updateQuickMessageMenu()
{
	if (this->_shortcuts.visible) {
		if (this->keysPressed[VK_UP] || this->keysPressed[VK_DOWN]) {
			this->_shortcutQuickSelection = (this->_shortcutQuickSelection + (this->keysPressed[VK_UP] ? 8 : 1)) % 9;
			playSound(0x27);
		}
	}
	for (unsigned i = 0; i < 9; i++) {
		if (!this->keysPressed['1' + i] && !this->keysPressed[VK_NUMPAD1 + i] &&
			!(this->_shortcuts.visible && this->keysPressed[VK_RETURN] && i == this->_shortcutQuickSelection))
			continue;
		if (quickMessages[i].empty())
			playSound(0x29);
		else {
			this->_sendMessage(quickMessages[i]);
			if (this->_shortcuts.visible) {
				this->_shortcutQuickSelection = i;
				this->_shortcuts.hide();
				this->_syncShortcutPage();
			} else
				this->_quickMessageMenuOpen = false;
			playSound(0x28);
		}
		return;
	}
}

void InLobbyMenu::_initQuickMessageSprites()
{
	LobbyPreparationTimer preparationTimer{"quick-message-labels"};
	for (unsigned i = 0; i < 9; i++) {
		if (this->_quickMessageSprites[i].texture.hasTexture()) continue;
		if (!this->_textureJobsRemaining || std::chrono::steady_clock::now() >= this->_textureDeadline) return;
		--this->_textureJobsRemaining;
		std::wstring label = std::to_wstring(i + 1) + L". " + (quickMessages[i].empty() ? L"(not configured)" : quickMessages[i]);
		int textureId = 0;

		if (!createTextTexture(textureId, label.c_str(), this->_chatFont, {360, 24}, &this->_quickMessageTextSizes[i]))
			continue;
		this->_quickMessageSprites[i].texture.setHandle(textureId, {360, 24});
		this->_quickMessageSprites[i].rect.width = this->_quickMessageTextSizes[i].x;
		this->_quickMessageSprites[i].rect.height = this->_quickMessageTextSizes[i].y;
		this->_quickMessageSprites[i].setSize({
			static_cast<unsigned>(this->_quickMessageTextSizes[i].x),
			static_cast<unsigned>(this->_quickMessageTextSizes[i].y)
		});
		if (quickMessages[i].empty())
			this->_quickMessageSprites[i].tint = SokuLib::Color{0x80, 0x80, 0x80, 0xFF};
	}
	this->_quickMessageSpritesReady = true;
}

void InLobbyMenu::_initChatPopupModeSprites()
{
	LobbyPreparationTimer preparationTimer{"popup-mode-labels"};
	const wchar_t *labels[3] = {
		chineseLanguage ? L"\u804A\u5929\u5F39\u51FA\uFF1A\u6240\u6709\u4EBA" : L"Chat popup: All players",
		chineseLanguage ? L"\u804A\u5929\u5F39\u51FA\uFF1A\u4EC5\u5BF9\u6218\u73A9\u5BB6" : L"Chat popup: Battle players only",
		chineseLanguage ? L"\u804A\u5929\u5F39\u51FA\uFF1A\u4ECE\u4E0D" : L"Chat popup: Never"
	};
	for (unsigned i = 0; i < 3; i++) {
		if (this->_chatPopupModeSprites[i].texture.hasTexture()) continue;
		if (!this->_textureJobsRemaining || std::chrono::steady_clock::now() >= this->_textureDeadline) return;
		--this->_textureJobsRemaining;
		int textureId = 0;
		SokuLib::Vector2i size;
		if (!createTextTexture(textureId, labels[i], this->_textBubbleFont, {300, 28}, &size, true))
			continue;
		this->_chatPopupModeSprites[i].texture.setHandle(textureId, {300, 28});
		this->_chatPopupModeSprites[i].rect = {0, 0, size.x, size.y};
		this->_chatPopupModeSprites[i].setSize(size.to<unsigned>());
	}
	this->_chatPopupModeSpritesReady = true;
}

void InLobbyMenu::_initInputBox()
{
	int ret;

	playSound(0x28);
	memset(this->keysPressed, 0, sizeof(this->keysPressed));
	this->_lastPressed = 0;
	this->_textTimer = 0;
	this->_buffer.clear();
	this->_buffer.push_back(0);
	this->_clearSelection();
	this->_privateMessageCompletions.clear();
	this->_privateMessageCompletionTimer = 0;

	this->textChanged = 3;
	this->_updateCompositionSprite();

	this->_textCursor.setPosition({CURSOR_STARTX, CURSOR_STARTY});
	this->_textCursorPosSize = 0;
	this->_textCursorPosIndex = 0;
	this->_textSprite[0].rect.left = 0;
	this->_editingText = true;

	CANDIDATEFORM candidate;
	RECT rect;

	GetWindowRect(SokuLib::window, &rect);

	int width = rect.right - rect.left;
	int height = rect.bottom - rect.top;
	float xRatio = width / 640.f;
	float yRatio = height / 480.f;
	POINT result = {
		static_cast<LONG>(this->_textCursor.getPosition().x * xRatio),
		static_cast<LONG>(this->_textCursor.getPosition().y * yRatio + this->_textCursor.getSize().y)
	};

	candidate.dwIndex = 0;
	candidate.dwStyle = CFS_CANDIDATEPOS;
	candidate.ptCurrentPos = result;
	if (this->immCtx)
		ImmSetCandidateWindow(this->immCtx, &candidate);
}

void InLobbyMenu::_clearSelection()
{
	this->_selectionStart = -1;
	this->_selectionEnd = -1;
}

bool InLobbyMenu::_hasSelection() const
{
	return this->_selectionStart >= 0 && this->_selectionEnd >= 0 && this->_selectionStart != this->_selectionEnd;
}

bool InLobbyMenu::_deleteSelection()
{
	if (!this->_hasSelection())
		return false;

	int realLen = this->_buffer.size() > 0 ? this->_buffer.size() - 1 : 0;
	int start = (std::min)(this->_selectionStart, this->_selectionEnd);
	int end = (std::max)(this->_selectionStart, this->_selectionEnd);
	if (start < 0)
		start = 0;
	if (end < 0)
		end = 0;
	if (start > realLen)
		start = realLen;
	if (end > realLen)
		end = realLen;

	if (start == end) {
		this->_clearSelection();
		return false;
	}

	this->_buffer.erase(this->_buffer.begin() + start, this->_buffer.begin() + end);
	if (this->_buffer.empty() || this->_buffer.back() != 0)
		this->_buffer.push_back(0);
	this->_updateTextCursor(start);
	this->_clearSelection();
	this->textChanged |= 1;
	return true;
}

std::wstring InLobbyMenu::_getSelectedText() const
{
	if (!this->_hasSelection())
		return {};

	int realLen = this->_buffer.size() > 0 ? this->_buffer.size() - 1 : 0;
	int start = (std::min)(this->_selectionStart, this->_selectionEnd);
	int end = (std::max)(this->_selectionStart, this->_selectionEnd);
	if (start < 0)
		start = 0;
	if (end < 0)
		end = 0;
	if (start > realLen)
		start = realLen;
	if (end > realLen)
		end = realLen;

	return std::wstring{this->_buffer.begin() + start, this->_buffer.begin() + end};
}

void InLobbyMenu::_copySelectionToClipboard()
{
	std::lock_guard<std::mutex> textLock(this->_textMutex);
	if (this->_buffer.empty())
		return;
	std::wstring text = this->_hasSelection() ? this->_getSelectedText() : std::wstring{this->_buffer.begin(), this->_buffer.end() - 1};

	if (text.empty())
		return;
	if (!OpenClipboard(SokuLib::window))
		return;
	EmptyClipboard();
	size_t bytes = (text.size() + 1) * sizeof(wchar_t);
	HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);

	if (!mem) {
		CloseClipboard();
		return;
	}
	wchar_t *data = static_cast<wchar_t *>(GlobalLock(mem));
	if (!data) {
		GlobalFree(mem);
		CloseClipboard();
		return;
	}
	memcpy(data, text.c_str(), bytes);
	GlobalUnlock(mem);
	SetClipboardData(CF_UNICODETEXT, mem);
	CloseClipboard();
}

void InLobbyMenu::_pasteFromClipboard()
{
	std::lock_guard<std::mutex> textLock(this->_textMutex);
	if (!OpenClipboard(SokuLib::window)) {
		playSound(0x29);
		return;
	}
	HANDLE handle = GetClipboardData(CF_UNICODETEXT);
	if (!handle) {
		CloseClipboard();
		playSound(0x29);
		return;
	}
	wchar_t *data = static_cast<wchar_t *>(GlobalLock(handle));
	if (!data) {
		CloseClipboard();
		playSound(0x29);
		return;
	}
	std::wstring clip = data;
	GlobalUnlock(handle);
	CloseClipboard();

	clip.erase(std::remove(clip.begin(), clip.end(), L'\r'), clip.end());
	std::replace(clip.begin(), clip.end(), L'\n', L' ');
	int realLen = this->_buffer.size() > 0 ? this->_buffer.size() - 1 : 0;
	int selectionLen = this->_hasSelection() ? std::abs(this->_selectionEnd - this->_selectionStart) : 0;
	int spaceLeft = CHAT_CHARACTER_LIMIT - 1 - (realLen - selectionLen);

	if (spaceLeft <= 0 || clip.empty()) {
		playSound(0x29);
		return;
	}
	if (clip.size() > static_cast<size_t>(spaceLeft))
		clip.resize(spaceLeft);
	this->_deleteSelection();
	this->_buffer.insert(this->_buffer.begin() + this->_textCursorPosIndex, clip.begin(), clip.end());
	this->_privateMessageCompletions.clear();
	this->_privateMessageCompletionTimer = 0;
	this->_updateTextCursor(this->_textCursorPosIndex + clip.size());
	this->textChanged |= 1;
	playSound(0x27);
}

void InLobbyMenu::_updateTextCursor(int pos)
{
	if (pos >= CHAT_CHARACTER_LIMIT)
		pos = CHAT_CHARACTER_LIMIT - 1;

	int computedSize = getTextSize(this->_buffer.substr(0, pos).c_str(), this->_chatFont, BOX_TEXTURE_SIZE).x;
	int newX = this->_textCursor.getPosition().x + computedSize - this->_textCursorPosSize;

	if (newX > CURSOR_ENDX) {
		//TODO
		this->_textSprite[0].rect.left += newX - CURSOR_ENDX;
		this->_textCursor.setPosition({CURSOR_ENDX, CURSOR_STARTY});
	} else if (newX < CURSOR_STARTX) {
		//TODO
		this->_textSprite[0].rect.left += newX - CURSOR_STARTX;
		this->_textCursor.setPosition({CURSOR_STARTX, CURSOR_STARTY});
	} else
		this->_textCursor.setPosition({newX, CURSOR_STARTY});
	this->_textCursorPosIndex = pos;
	this->_textCursorPosSize = computedSize;

	CANDIDATEFORM candidate;
	RECT rect;

	GetWindowRect(SokuLib::window, &rect);

	int width = rect.right - rect.left;
	int height = rect.bottom - rect.top;
	float xRatio = width / 640.f;
	float yRatio = height / 480.f;
	POINT result = {
		static_cast<LONG>(this->_textCursor.getPosition().x * xRatio),
		static_cast<LONG>(this->_textCursor.getPosition().y * yRatio + this->_textCursor.getSize().y)
	};

	candidate.dwIndex = 0;
	candidate.dwStyle = CFS_CANDIDATEPOS;
	candidate.ptCurrentPos = result;
	if (this->immCtx)
		ImmSetCandidateWindow(this->immCtx, &candidate);
}

bool InLobbyMenu::_handleLocalTeleport(const std::wstring &msg)
{
	if (msg.size() < 3 || _wcsnicmp(msg.c_str(), L"/tp", 3) != 0 || (msg.size() != 3 && !iswspace(msg[3])))
		return false;

	auto showError = [this](const std::string &chinese, const std::string &english) {
		this->_addMessageToList(0xFF0000, 0, chinese + "\n" + english);
	};
	if (this->_currentMachine || SokuLib::sceneId != SokuLib::SCENE_TITLE) {
		showError("请先离开对战机或观战机再使用 /tp。", "Leave the battle or spectator machine before using /tp.");
		return true;
	}
	if (this->_currentElevator) {
		showError("在电梯内无法使用 /tp。", "You cannot use /tp while inside an elevator.");
		return true;
	}
	std::wstring argument = msg.substr(3);
	while (!argument.empty() && iswspace(argument.front()))
		argument.erase(argument.begin());
	while (!argument.empty() && iswspace(argument.back()))
		argument.pop_back();
	if (argument.empty()) {
		showError("用法：/tp <玩家>", "Usage: /tp <player>");
		return true;
	}

	const Player *target = nullptr;
	if (argument.front() == L'@') {
		try {
			auto name = convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(argument.substr(1));
			for (const auto &[id, player] : this->_playersById)
				if (player && player->name == name) {
					target = player;
					break;
				}
		} catch (...) {
			showError("玩家名称无效。", "Invalid player name.");
			return true;
		}
	} else {
		try {
			size_t parsed = 0;
			auto id = std::stoul(argument, &parsed);
			if (parsed != argument.size() || id > UINT32_MAX)
				throw std::invalid_argument("invalid player id");
			auto found = this->_playersById.find(static_cast<uint32_t>(id));
			if (found != this->_playersById.end())
				target = found->second;
		} catch (...) {
			showError("玩家必须使用数字 ID 或准确的 @名称。", "Player must be an id or an exact @name.");
			return true;
		}
	}
	if (!target) {
		showError("找不到该玩家。", "Cannot find that player.");
		return true;
	}
	auto me = this->_connection->getMe();
	if (!me) {
		showError("你的大厅角色尚未准备好。", "Your lobby player is not ready.");
		return true;
	}
	if (target->id == me->id) {
		showError("你已经在自己的位置。", "You are already at your own position.");
		return true;
	}

	auto now = std::chrono::steady_clock::now();
	if (now < this->_nextTeleportAt) {
		auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(this->_nextTeleportAt - now);
		auto seconds = (remaining.count() + 999) / 1000;
		showError(
			"还需等待 " + std::to_string(seconds) + " 秒才能再次使用 /tp。",
			"You can use /tp again in " + std::to_string(seconds) + " seconds."
		);
		return true;
	}

	auto &background = lobbyData->backgrounds[this->_background];
	unsigned targetPlatform = static_cast<unsigned>(background.platforms.size());
	for (unsigned i = 0; i < background.platforms.size(); i++) {
		const auto &platform = background.platforms[i];
		if (
			target->pos.y == static_cast<uint32_t>(platform.pos.y) &&
			target->pos.x >= static_cast<uint32_t>(platform.pos.x) &&
			target->pos.x <= static_cast<uint32_t>(platform.pos.x + platform.width)
		) {
			targetPlatform = i;
			break;
		}
	}
	if (targetPlatform == background.platforms.size()) {
		showError("该玩家不在可到达的平台上。", "That player is not on a reachable platform.");
		return true;
	}

	this->_currentPlatform = targetPlatform;
	me->pos = target->pos;
	me->dir &= 0b10000;
	Lobbies::PacketMove move{0, me->dir};
	Lobbies::PacketPosition position{0, me->pos.x, me->pos.y, me->dir, me->battleStatus};
	this->_connection->send(&move, sizeof(move));
	this->_connection->send(&position, sizeof(position));
	this->_nextTeleportAt = now + std::chrono::minutes(1);
	this->_addMessageToList(0x00FFFF, 0, "Teleported to " + target->name + ".");
	return true;
}

bool InLobbyMenu::_handleLocalRating(const std::wstring &msg)
{
	constexpr size_t commandSize = 7;
	if (msg.size() < commandSize || _wcsnicmp(msg.c_str(), L"/rating", commandSize) != 0 ||
		(msg.size() > commandSize && !iswspace(msg[commandSize]))) return false;
	auto error = [this](const char *zh, const char *en) {
		this->_addMessageToList(0xFF0000, 0, chineseLanguage ? zh : en);
	};
	auto argument = msg.substr(commandSize);
	const auto begin = argument.find_first_not_of(L" \t\r\n");
	if (begin == std::wstring::npos) {
		error("用法：/rating <玩家 ID 或 @玩家名>", "Usage: /rating <player ID or @name>");
		return true;
	}
	argument = argument.substr(begin, argument.find_last_not_of(L" \t\r\n") - begin + 1);
	std::string name;
	try {
		if (argument.front() == L'@') {
			std::wstring unescaped;
			for (size_t i = 1; i < argument.size(); ++i) {
				if (argument[i] == L'\\' && i + 1 < argument.size()) ++i;
				unescaped += argument[i];
			}
			name = convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(unescaped);
		} else {
			if (!std::all_of(argument.begin(), argument.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
				throw std::invalid_argument("invalid player id");
			const auto id = std::stoull(argument);
			if (!id || id > UINT32_MAX) throw std::invalid_argument("invalid player id");
			const auto found = this->_playersById.find(static_cast<uint32_t>(id));
			if (found != this->_playersById.end() && found->second) name = found->second->name;
			if (name.empty()) {
				std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
				if (this->_recentOpponent && this->_recentOpponent->playerId == id)
					name = this->_recentOpponent->playerName;
			}
		}
	} catch (...) {
		error("玩家必须使用数字 ID 或 @玩家名。", "Use a numeric player ID or @name.");
		return true;
	}
	if (!ClientNames::validRatingName(name)) {
		error("找不到该玩家或玩家名称无效。", "Player not found or invalid player name.");
		return true;
	}
	if (!lobbyData) return true;
	if (std::any_of(this->_pendingRatingQueries.begin(), this->_pendingRatingQueries.end(),
		[&](const auto &query) { return query.name == name; })) {
		error("正在查询该玩家，请稍候。", "This player's rating is already being queried.");
		return true;
	}
	if (this->_pendingRatingQueries.size() >= 8) {
		error("待处理的等级分查询过多，请稍后重试。", "Too many pending rating queries. Try again shortly.");
		return true;
	}
	// Network queries are independent of whether the user displays rating cards.
	auto &ratings = lobbyData->relativeRatings();
	ratings.setEnabled(true);
	RelativeRatings::Rating rating;
	if (ratings.lookup(name, rating)) this->_showRatingQueryResult(name, rating);
	else {
		this->_pendingRatingQueries.push_back({name, std::chrono::steady_clock::now() + std::chrono::seconds(60)});
		this->_addMessageToList(0x00FFFF, 0, (chineseLanguage ? "正在查询等级分：" : "Querying rating: ") + name);
		this->_nextRatingQueryPoll = {};
	}
	return true;
}

void InLobbyMenu::_showRatingQueryResult(const std::string &name, const RelativeRatings::Rating &rating)
{
	auto score = [](double value) {
		std::ostringstream text;
		text << std::fixed << std::setprecision(0) << value;
		return text.str();
	};
	std::string result = (chineseLanguage ? "[等级分] " : "[Rating] ") + name + "\n" +
		(chineseLanguage ? "总分：" : "Overall: ") + score(rating.value) + " \xC2\xB1" + score(rating.deviation * 2.0) +
		" (" + std::to_string(rating.games) + (chineseLanguage ? "局)" : " games)");
	for (size_t i = 0; i < rating.characters.size() && i < 4; ++i) {
		const auto &character = rating.characters[i];
		const auto label = chineseLanguage ? convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(ratingCharacterName(character.code)) : character.code;
		result += "\n" + label + ": " + score(character.rating) +
			" (" + std::to_string(character.games) + (chineseLanguage ? "局)" : " games)");
	}
	this->_addMessageToList(0x00FFFF, 0, result);
}

void InLobbyMenu::_updateRatingQueries()
{
	if (!lobbyData || !this->_connection->isInit()) { this->_pendingRatingQueries.clear(); return; }
	const auto now = std::chrono::steady_clock::now();
	if (this->_pendingRatingQueries.empty() || now < this->_nextRatingQueryPoll) return;
	this->_nextRatingQueryPoll = now + std::chrono::milliseconds(250);
	auto &ratings = lobbyData->relativeRatings();
	for (auto query = this->_pendingRatingQueries.begin(); query != this->_pendingRatingQueries.end();) {
		RelativeRatings::Rating rating;
		if (ratings.lookup(query->name, rating)) this->_showRatingQueryResult(query->name, rating);
		else {
			const auto status = ratings.requestStatus(query->name);
			if (status.state == RatingRequests::State::Loading && now < query->deadline) { ++query; continue; }
			const auto detail = status.state == RatingRequests::State::Loading ?
				(chineseLanguage ? L"查询尚未完成，请稍后重试。" : L"Query is taking too long. Try again shortly.") :
				RatingRequests::text(status, chineseLanguage);
			this->_addMessageToList(status.state == RatingRequests::State::NoRecord ? 0xFFFF00 : 0xFF0000, 0,
				(chineseLanguage ? "[等级分] " : "[Rating] ") + query->name + (chineseLanguage ? "：" : ": ") +
				convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(detail));
		}
		query = this->_pendingRatingQueries.erase(query);
	}
}

bool InLobbyMenu::_handleLocalHelp(const std::wstring &msg)
{
	std::wstring command = msg;
	while (!command.empty() && iswspace(command.front()))
		command.erase(command.begin());
	while (!command.empty() && iswspace(command.back()))
		command.pop_back();
	if (chineseLanguage) {
		if (command.size() < 5 || _wcsnicmp(command.c_str(), L"/help", 5) != 0)
			return false;
		if (command.size() > 5 && !iswspace(command[5]))
			return false;

		auto addChineseHelp = [this](const wchar_t *text, unsigned color = 0xFFFF00) {
			this->_addMessageToList(
				color,
				0,
				convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(text)
			);
		};
		if (command.size() == 5) {
			addChineseHelp(
				L"可用指令：\n"
				L"/help [指令]\n"
				L"/join <玩家>\n"
				L"/list\n"
				L"/msg <玩家> <消息>\n"
				L"/report [玩家] <原因>\n"
				L"/tp <玩家>\n"
				L"/rating <玩家>\n"
				L"/block <玩家>\n"
				L"/unblock <玩家名>\n"
				L"/blocklist\n"
				L"玩家联想：输入玩家后使用 Tab 或上下键选择。"
			);
			return true;
		}

		auto argument = command.substr(6);
		while (!argument.empty() && iswspace(argument.front()))
			argument.erase(argument.begin());
		while (!argument.empty() && iswspace(argument.back()))
			argument.pop_back();
		if (!argument.empty() && argument.front() == L'/')
			argument.erase(argument.begin());

		const wchar_t *helpText = nullptr;
		if (_wcsicmp(argument.c_str(), L"help") == 0)
			helpText = L"/help [指令]：显示全部指令，或查看指定指令的详细帮助。\n示例：\n/help\n/help report";
		else if (_wcsicmp(argument.c_str(), L"join") == 0)
			helpText = L"/join <玩家>：加入该玩家所在的对战机。支持数字 ID 或准确的 @玩家名。\n示例：\n/join 1\n/join @PinkySmile";
		else if (_wcsicmp(argument.c_str(), L"list") == 0)
			helpText = L"/list：显示当前大厅内所有玩家的 ID 和名称。";
		else if (_wcsicmp(argument.c_str(), L"msg") == 0)
			helpText = L"/msg <玩家> <消息>：向玩家发送私聊消息。支持数字 ID 或准确的 @玩家名。\n示例：\n/msg 1 你好\n/msg @PinkySmile 你好";
		else if (_wcsicmp(argument.c_str(), L"report") == 0)
			helpText =
				L"/report [玩家] <原因>\n"
				L"举报内容只有管理员可见。\n"
				L"如举报在线玩家，可指定数字 ID 或 @玩家名。\n"
				L"如举报玩家不在大厅内，可省略玩家直接填写原因。\n"
				L"举报后请将证据发到群178884533，或私聊群管理员。\n"
				L"示例：\n"
				L"/report @PinkySmile 多次骚扰\n"
				L"/report 被举报人已经离开大厅";
		else if (_wcsicmp(argument.c_str(), L"tp") == 0)
			helpText = L"/tp <玩家>：传送到指定玩家的位置。支持数字 ID 或准确的 @玩家名；冷却时间为60秒，在对战机、观战机或电梯内无法使用。\n示例：\n/tp 1\n/tp @PinkySmile";
		else if (_wcsicmp(argument.c_str(), L"rating") == 0)
			helpText = L"/rating <玩家>：查询等级分、偏差及最多四个常用角色评分，括号内为对局数。支持数字 ID 或 @玩家名，支持 Tab 和上下键联想；仅自己可见，不需要开启评分卡片。\n示例：\n/rating 1\n/rating @PinkySmile";
		else if (_wcsicmp(argument.c_str(), L"block") == 0)
			helpText = L"/block <玩家>：阻止该玩家以对战者身份连接你。支持数字 ID 或准确的 @玩家名。\n示例：\n/block 1\n/block @PinkySmile";
		else if (_wcsicmp(argument.c_str(), L"blocklist") == 0)
			helpText = L"/blocklist：查看当前黑名单。名单保存在模组目录 blocklist.dat。";
		else if (_wcsicmp(argument.c_str(), L"unblock") == 0)
			helpText = L"/unblock <玩家名>：从屏蔽名单移除玩家。联想内容来自现有屏蔽名单。\n示例：\n/unblock PinkySmile";

		if (helpText)
			addChineseHelp(helpText);
		else {
			std::wstring error = L"未知指令：" + argument + L"。使用 /help 查看可用指令。";
			addChineseHelp(error.c_str(), 0xFF0000);
		}
		return true;
	}
	if (_wcsicmp(command.c_str(), L"/help") == 0) {
		this->_addMessageToList(
			0xFFFF00,
			0,
			"Client commands:\n/tp <player>\n/rating <player>\n/block <player>\n/unblock <name>\n/blocklist\n/report [player] <reason>: The player is optional; omit it if they have left the lobby. Then send supporting evidence in QQ group 178884533 or privately message an administrator from the group.\nPlayer completion: use Tab or Up/Down after /msg, /report, /join, /tp, /rating, /block, or /unblock."
		);
		return false;
	}
	if (command.size() < 6 || _wcsnicmp(command.c_str(), L"/help", 5) != 0 || !iswspace(command[5]))
		return false;

	auto argument = command.substr(6);
	while (!argument.empty() && iswspace(argument.front()))
		argument.erase(argument.begin());
	while (!argument.empty() && iswspace(argument.back()))
		argument.pop_back();
	if (!argument.empty() && argument.front() == L'/')
		argument.erase(argument.begin());
	if (_wcsicmp(argument.c_str(), L"rating") == 0) {
		this->_addMessageToList(0xFFFF00, 0, "/rating <player>: Privately query overall rating, deviation and up to four character ratings. Parentheses show games played. Use a numeric ID or @name; Tab and Up/Down completion is supported. Works with rating cards turned off.\nExample:\n/rating 1\n/rating @PinkySmile");
		return true;
	}
	if (_wcsicmp(argument.c_str(), L"tp") != 0 && _wcsicmp(argument.c_str(), L"block") != 0 && _wcsicmp(argument.c_str(), L"blocklist") != 0 && _wcsicmp(argument.c_str(), L"unblock") != 0)
		return false;

	this->_addMessageToList(0xFFFF00, 0,
		_wcsicmp(argument.c_str(), L"tp") == 0
		? "/tp <player>: Teleport to a player by id or exact @name. Has a 60-second cooldown and cannot be used at a battle machine, spectator machine, or inside an elevator.\nExample:\n/tp 1\n/tp @PinkySmile"
		: _wcsicmp(argument.c_str(), L"block") == 0
		? "/block <player>: Prevent a player from connecting to you as an opponent. Use an id or exact @name."
		: _wcsicmp(argument.c_str(), L"blocklist") == 0
		? "/blocklist: Show the current blacklist. The list is stored in blocklist.dat."
		: "/unblock <name>: Remove a player from the block list. Completions come from the current block list.\nExample:\n/unblock PinkySmile"
	);
	return true;
}

bool InLobbyMenu::_handleLocalBlock(const std::wstring &msg)
{
	bool removing = msg.size() >= 8 && _wcsnicmp(msg.c_str(), L"/unblock", 8) == 0 && (msg.size() == 8 || iswspace(msg[8]));
	bool adding = msg.size() >= 6 && _wcsnicmp(msg.c_str(), L"/block", 6) == 0 && (msg.size() == 6 || iswspace(msg[6]));
	bool listing = msg.size() >= 10 && _wcsnicmp(msg.c_str(), L"/blocklist", 10) == 0 && (msg.size() == 10 || iswspace(msg[10]));
	if (!adding && !removing && !listing)
		return false;
	auto show = [this](unsigned color, const std::string &chinese, const std::string &english) {
		this->_addMessageToList(color, 0, chineseLanguage ? chinese : english);
	};
	std::wstring argument = msg.substr(listing ? 10 : removing ? 8 : 6);
	while (!argument.empty() && iswspace(argument.front()))
		argument.erase(argument.begin());
	while (!argument.empty() && iswspace(argument.back()))
		argument.pop_back();
	if (listing) {
		if (!argument.empty()) {
			show(0xFF0000, "用法：/blocklist", "Usage: /blocklist");
			return true;
		}
		auto names = Blocklist::list();
		if (names.empty())
			show(0xFFFF00, "屏蔽名单为空。", "The block list is empty.");
		else {
			std::string result = chineseLanguage ? "已屏蔽的玩家：" : "Blocked players:";
			for (const auto &name : names)
				result += "\n" + name;
			this->_addMessageToList(0xFFFF00, 0, result);
		}
		return true;
	}
	if (argument.empty()) {
		show(0xFF0000, removing ? "用法：/unblock <玩家名>" : "用法：/block <玩家>", removing ? "Usage: /unblock <name>" : "Usage: /block <player>");
		return true;
	}
	std::string name;
	try {
		if (removing) {
			std::wstring unescaped;
			unescaped.reserve(argument.size());
			for (size_t i = 0; i < argument.size(); i++) {
				if (argument[i] == L'\\' && i + 1 < argument.size())
					i++;
				unescaped += argument[i];
			}
			argument = std::move(unescaped);
		}
		if (!removing && argument.front() != L'@') {
			size_t parsed = 0;
			auto id = std::stoul(argument, &parsed);
			if (parsed != argument.size() || id > UINT32_MAX)
				throw std::invalid_argument("invalid player id");
			auto found = this->_playersById.find(static_cast<uint32_t>(id));
			if (found == this->_playersById.end() || !found->second) {
				std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
				if (this->_recentOpponent && this->_recentOpponent->playerId == id)
					name = this->_recentOpponent->playerName;
				else {
					show(0xFF0000, "找不到该玩家。", "Cannot find that player.");
					return true;
				}
			} else {
				name = found->second->name;
			}
		} else {
			if (!argument.empty() && argument.front() == L'@')
				argument.erase(argument.begin());
			name = convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(argument);
		}
	} catch (...) {
		show(0xFF0000, "玩家必须使用数字 ID 或准确的 @名称。", "Player must be an id or an exact @name.");
		return true;
	}
	const auto result=removing ? Blocklist::remove(name) : Blocklist::add(name);
	if (result==Blocklist::EditResult::SaveFailed) {
		show(0xFF0000, "无法保存屏蔽名单。", "Could not save the block list.");
		return true;
	}
	if (removing) {
		if (result==Blocklist::EditResult::Saved) {
			show(0x00FFFF, "已从屏蔽名单移除：" + name, "Removed from the block list: " + name);
			this->_syncBlocklistToServer();
		} else
			show(0xFF0000, "屏蔽名单中没有：" + name, "Not found in the block list: " + name);
	} else {
		const auto added=result==Blocklist::EditResult::Saved;
		this->_syncBlocklistToServer();
		bool recentOpponent = false;
		{
			std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
			recentOpponent = this->_recentOpponent && this->_recentOpponent->playerName == name;
		}
		if (recentOpponent)
			this->_requestRecentOpponentIp();
		show(
			added ? 0x00FFFF : 0xFFFF00,
			(added ? "已屏蔽：" : "该玩家已在屏蔽名单中：") + name,
			(added ? "Blocked: " : "Already blocked: ") + name
		);
	}
	return true;
}

void InLobbyMenu::_syncBlocklistToServer()
{
	if (!this->_serverBlocklistSupported)
		return;
	auto sendCommand = [this](const std::string &command) {
		Lobbies::PacketMessage packet{0, 0, command};
		this->_connection->send(&packet, sizeof(packet));
	};
	auto encodeHex = [](const std::string &value) {
		static constexpr char digits[] = "0123456789abcdef";
		std::string result;
		result.reserve(value.size() * 2);
		for (auto c : value) {
			auto byte = static_cast<unsigned char>(c);
			result.push_back(digits[byte >> 4]);
			result.push_back(digits[byte & 0xF]);
		}
		return result;
	};
	sendCommand("/__blockreset");
	for (const auto &entry : Blocklist::entries()) {
		sendCommand("/__blockname " + encodeHex(entry.name));
		for (const auto &ip : entry.ips)
			sendCommand("/__blockipentry " + ip);
	}
	sendCommand("/__blockready");
}

void InLobbyMenu::_probeBlocklistServer()
{
	// Some deployed block-enabled servers predate BLOCKCAP1 but already support
	// list synchronization and opponent-IP lookup. Optimistically enable the
	// private commands; truly old servers only return hidden errors, which the
	// message handler suppresses.
	this->_serverBlocklistSupported = true;
	Lobbies::PacketMessage packet{0, 0, "/__blockcap"};
	this->_connection->send(&packet, sizeof(packet));
	this->_syncBlocklistToServer();
}

void InLobbyMenu::_requestRecentOpponentIp()
{
	if (!this->_serverBlocklistSupported)
		return;
	Lobbies::PacketMessage packet{0, 0, "/__blockopponentip"};
	this->_connection->send(&packet, sizeof(packet));
}

std::optional<std::string> InLobbyMenu::_getBlacklistedBattlePlayer(unsigned machineId) const
{
	unsigned battlePlayers = 0;
	const Player *blockedPlayer = nullptr;
	for (const auto &player : this->_playersCopy) {
		if (
			player.machineId != machineId ||
			(player.battleStatus != Lobbies::BATTLE_STATUS_WAITING &&
			 player.battleStatus != Lobbies::BATTLE_STATUS_PLAYING)
		)
			continue;
		battlePlayers++;
		if (Blocklist::contains(player.name))
			blockedPlayer = &player;
	}

	// Two occupied battle seats mean that pressing Z is a spectate request.
	// Blocking affects opponents, not spectators, so preserve that interaction.
	if (battlePlayers >= 2 || !blockedPlayer)
		return std::nullopt;
	return blockedPlayer->name;
}

void InLobbyMenu::_sendMessage(const std::wstring &msg)
{
	if (this->_handleLocalHelp(msg))
		return;
	if (this->_handleLocalBlock(msg))
		return;
	if (this->_handleLocalTeleport(msg))
		return;
	if (this->_handleLocalRating(msg))
		return;
	std::string encoded;
	std::wstring token;
	std::wstring currentEmote;
	bool colon = false;
	bool skip = false;

	encoded.reserve(msg.size());
	token.reserve(msg.size());
	for (auto c : msg) {
		if (!skip && c == ':') {
			colon = !colon;
			if (colon)
				continue;

			auto it = lobbyData->emotesByName.find(convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(currentEmote));

			if (it == lobbyData->emotesByName.end()) {
				token += L':';
				token += currentEmote;
				token += L':';
			} else if (lobbyData->isLocked(*it->second)) {
				this->_addMessageToList(0xAFAFAF, 0, "You can't use :" + convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(currentEmote) + ": because you didn't unlock it.");
				token += L':';
				token += currentEmote;
				token += L':';
			} else {
				auto nb = it->second->id;

				encoded += convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(token);
				encoded += '\x01';
				for (int i = 0; i < 2; i++) {
					encoded += static_cast<char>((nb & 0x7F) | 0x80);
					nb >>= 7;
				}
				token.clear();
			}
			currentEmote.clear();
		} else
			(colon ? currentEmote : token) += c;
	}
	encoded += convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(token);
	if (colon) {
		encoded += ':';
		encoded += convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(currentEmote);
	}

	size_t pos = encoded.find("bgs");

	if (
		pos != std::string::npos &&
		(pos == 0 || !isalpha(encoded[pos-1])) &&
		(pos + 3 == encoded.size() - 1 || !isalpha(encoded[pos + 3]))
	) {
		encoded.erase(encoded.begin() + pos, encoded.begin() + pos + 3);
		encoded.insert(pos, "GGs, thanks for the games. It was very nice playing with you, let's play again later");
	}

	Lobbies::PacketMessage msgPacket{0, 0, encoded};

	this->_connection->send(&msgPacket, sizeof(msgPacket));
}

void InLobbyMenu::_sendEmote(const LobbyData::Emote &emote)
{
	std::string encoded(1, '\x01');
	auto id = emote.id;

	for (int i = 0; i < 2; i++) {
		encoded += static_cast<char>((id & 0x7F) | 0x80);
		id >>= 7;
	}
	Lobbies::PacketMessage msgPacket{0, 0, encoded};

	this->_connection->send(&msgPacket, sizeof(msgPacket));
}

void InLobbyMenu::updateChat(bool inGame)
{
	if (!_disconnected && !_connection->isInit() && SokuLib::sceneId != SokuLib::SCENE_TITLE) {
		// These hooks run during select, loading and gameplay, where the
		// lobby menu is suspended. Never consume game input on this path.
		try { _processJoining(); }
		catch (const std::exception &e) {
			_disconnected = true;
			fprintf(stderr, "Background lobby reconnect failed: %s\n", e.what());
		}
		return;
	}
	this->_updateRatingQueries();
	// Prune even while hidden, on the game thread so texture destruction is safe.
	std::list<Message> retiredMessages;
	{
		std::lock_guard<std::mutex> lock(_chatMessagesMutex);
		const auto limit = (std::max)(1u, (std::min)(maxChatMessages, 10000u));
		while (_chatMessages.size() > limit) {
			auto last = std::prev(_chatMessages.end());
			retiredMessages.splice(retiredMessages.end(), _chatMessages, last);
		}
	}
	// Host callbacks must execute on the game thread, not the message-box worker.
	if (_connection->isInit() && _connection->getMe() && SokuLib::sceneId != SokuLib::SCENE_TITLE &&
		_connection->getMe()->battleStatus == Lobbies::BATTLE_STATUS_WAITING) {
		_connection->getMe()->battleStatus = Lobbies::BATTLE_STATUS_PLAYING;
		Lobbies::PacketBattleStatusUpdate status{0, Lobbies::BATTLE_STATUS_PLAYING};
		_connection->send(&status, sizeof(status)); _connection->sendGameInfo();
	}
	this->_connection->setSpectatingScene(
		SokuLib::sceneId == SokuLib::SCENE_LOADINGWATCH ||
		SokuLib::sceneId == SokuLib::SCENE_BATTLEWATCH ||
		SokuLib::newSceneId == SokuLib::SCENE_LOADINGWATCH ||
		SokuLib::newSceneId == SokuLib::SCENE_BATTLEWATCH
	);
	if (this->_privateMessageCompletionTimer && !--this->_privateMessageCompletionTimer) {
		this->_privateMessageCompletions.clear();
		this->_commandTabCycleArmed = false;
	}
	if (this->_disconnected || !_connection->isInit())
		return;
	const bool outsideLobby = SokuLib::sceneId != SokuLib::SCENE_TITLE;
	if (outsideLobby != this->_textBubblesOutsideLobby) {
		this->_clearTextBubbles();
		this->_textBubblesOutsideLobby = outsideLobby;
	}
	const bool blockChatInput =
		SokuLib::sceneId == SokuLib::SCENE_BATTLECL ||
		SokuLib::sceneId == SokuLib::SCENE_BATTLESV ||
		SokuLib::newSceneId == SokuLib::SCENE_BATTLECL ||
		SokuLib::newSceneId == SokuLib::SCENE_BATTLESV;
	if (outsideLobby)
		this->_updateShortcuts(true);
	this->_inputBoxUpdate(blockChatInput);
	if (this->_chatPopupModeTimer)
		this->_chatPopupModeTimer--;
	if (this->_editingText)
		this->_chatTimer = 300;
	else if (
		inGame &&
		!this->_battleOpponentChatPopup.load(std::memory_order_relaxed) &&
		!this->_errorChatPopup.load(std::memory_order_relaxed)
	)
		this->_chatTimer = this->_chatSeat.tint.a != 0;
	if (this->_chatTimer) {
		this->_chatTimer--;

		unsigned char alpha = this->_chatTimer > 120 ? 255 : (this->_chatTimer * 255 / 120);

		this->_chatSeat.tint.a = alpha;
	} else {
		this->_battleOpponentChatPopup.store(false, std::memory_order_relaxed);
		this->_errorChatPopup.store(false, std::memory_order_relaxed);
	}
}

void InLobbyMenu::_renderBattleChatHint()
{
	auto now = std::chrono::steady_clock::now();
	if (!battleChatHoldMs || !this->_battleChatActive || this->_editingText || now >= this->_battleChatHintUntil)
		return;
	auto elapsed = this->_battleChatHolding
		? std::chrono::duration_cast<std::chrono::milliseconds>(now - this->_battleChatHoldStarted).count() : 0;
	int remaining = (std::max)(1, static_cast<int>((battleChatHoldMs - (std::min)(static_cast<long long>(battleChatHoldMs), elapsed) + 999) / 1000));
	const auto seconds = std::to_wstring((battleChatHoldMs + 999) / 1000);
	std::wstring text = chineseLanguage
		? L"\u957F\u6309\u804A\u5929\u952E " + seconds + L" \u79D2\u6253\u5F00\u5BF9\u8BDD\u6846"
		: L"Hold the chat key for " + seconds + L" seconds to open chat";
	text += chineseLanguage ? L"  -  \u5269\u4F59 " : L"  -  ";
	text += std::to_wstring(remaining);
	text += chineseLanguage ? L" \u79D2" : L"s remaining";
	if (text != this->_battleChatHintText) {
		int textureId = 0;
		SokuLib::Vector2i size;
		if (createTextTexture(textureId, text.c_str(), this->_textBubbleFont, {480, 28}, &size, true)) {
			this->_battleChatHintSprite.texture.setHandle(textureId, {480, 28});
			this->_battleChatHintSprite.rect = {0, 0, size.x, size.y};
			this->_battleChatHintSprite.setSize(size.to<unsigned>());
			this->_battleChatHintSprite.setPosition({320 - size.x / 2, 374});
			this->_battleChatHintText = text;
		}
	}
	SokuLib::DrawUtils::RectangleShape panel;
	panel.setPosition({72, 366});
	panel.setSize({496, 48});
	panel.setBorderColor(SokuLib::Color{0x78, 0x80, 0x90, 0xD0});
	panel.setFillColor(SokuLib::Color{0x12, 0x16, 0x20, 0xD0});
	panel.draw();
	this->_battleChatHintSprite.draw();
	// Avoid RectangleShape's asymmetric corner offsets and outline on this thin bar.
	auto drawBar = [](unsigned width, D3DCOLOR color) {
		if (!width)
			return;
		const float left = 83.5f;
		const float top = 403.5f;
		const float right = left + width;
		SokuLib::DrawUtils::Vertex vertices[] = {
			{left, top, 0, 1, color, 0, 0},
			{right, top, 0, 1, color, 0, 0},
			{right, top + 4, 0, 1, color, 0, 0},
			{left, top + 4, 0, 1, color, 0, 0}
		};
		SokuLib::textureMgr.setTexture(0, 0);
		SokuLib::pd3dDev->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, vertices, sizeof(*vertices));
	};
	drawBar(472, 0xFF343E50);
	drawBar(static_cast<unsigned>((std::min)(static_cast<long long>(battleChatHoldMs), elapsed) * 472 / battleChatHoldMs), 0xFF7FA6D9);
}

void InLobbyMenu::renderChat()
{
	ClientPerformance::Scope performance(ClientPerformance::Stage::ChatRender);
	if (this->_disconnected)
		return;
	// Battle/select scene hooks render chat without calling onRender().
	if (!this->_inLobbyRender) {
		this->_textureTimeRemaining = std::chrono::milliseconds(3);
		this->_textureJobsRemaining = 4;
	}
	this->_textureDeadline = std::chrono::steady_clock::now() + this->_textureTimeRemaining;
	if (this->_chatSeat.tint.a) {
		this->_chatSeat.draw();
		std::list<Message> chatMessagesToRemove;

		std::lock_guard<std::mutex> lock(this->_chatMessagesMutex);
	
		auto remaining = this->_chatOffset;
		unsigned texturesBuilt = 0;
		LobbyPreparationTimer preparationTimer{"chat-text-preparation-and-render"};
		SokuLib::Vector2i pos{292, 180};

		for (auto it = this->_chatMessages.begin(); it != this->_chatMessages.end(); it++) {
			Message &msg = *it;

			if (pos.y <= 3) {
				// msg.farUp = true;
				break;
			}

			// create sprites if they haven't been created
			if (msg.lazy_message.has_value()) {
				if (texturesBuilt >= 2 || !this->_textureJobsRemaining || std::chrono::steady_clock::now() >= this->_textureDeadline) break;
				++texturesBuilt;
				--this->_textureJobsRemaining;
				auto m = it;
				const bool preserveScrollAnchor = msg.preserveScrollAnchor && this->_chatOffset != 0;
				unsigned generatedHeight = 0;
				std::string line;
				std::string word;
				std::string token;
				unsigned startPos = 0;
				unsigned pos = 0;
				unsigned wordPos = 0;
				unsigned skip = 0;
				unsigned short emoteId;
				unsigned char emoteCtr = 0;
				auto pushText = [&]{
					if (line.empty())
						return;

					m->text.emplace_back();

					auto &txt = m->text.back();
					int texId = 0;

					if (msg.lazy_message->colorOverride)
						txt.sprite.tint = *msg.lazy_message->colorOverride;
					else if (msg.lazy_message->player == 0)
						txt.sprite.tint = msg.lazy_message->channel;
					//txt.sprite.texture.createFromText(line.c_str(), this->_chatFont, {350, 300}, &txt.realSize);
					// Each fragment is a single line. The old 300px surface paid for
					// ten times the pixels on every upload and shadow pass.
					if (!createTextTexture(texId, convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(line).c_str(), this->_chatFont, {350, 32}, &txt.realSize)) {
						puts("Error creating text texture");
						m->text.pop_back();
						startPos = pos;
						line.clear();
						return;
					}
					txt.sprite.texture.setHandle(texId, {350, 32});
					txt.sprite.rect.width = txt.realSize.x;
					txt.sprite.rect.height = txt.realSize.y;
					txt.pos.x = startPos;
					if (!m->emotes.empty())
						txt.pos.y = (txt.realSize.y - EMOTE_SIZE) / 2;
					startPos = pos;
					line.clear();
				};
				auto getLineHeight = [](const Message &message) {
					int height = message.emotes.empty() ? 0 : EMOTE_SIZE;
					for (const auto &text : message.text)
						height = max(height, text.realSize.y);
					return static_cast<unsigned>(height);
				};
				auto nextLine = [&]{
					pushText();
					if (preserveScrollAnchor)
						generatedHeight += getLineHeight(*m);
					m = this->_chatMessages.emplace(m);
					pos = 0;
				};
				size_t lastTokenSize = 0;

				line.reserve(msg.lazy_message->msg.size());
				word.reserve(msg.lazy_message->msg.size());
				for (unsigned char c : msg.lazy_message->msg) {
					if (emoteCtr) {
						emoteId |= (c & 0x7F) << ((2 - emoteCtr) * 7);
						emoteCtr--;
						if (!emoteCtr) {
							if (pos + EMOTE_SIZE > MAX_LINE_SIZE) {
								nextLine();
								startPos = 0;
							}
							m->emotes.emplace_back();
							if (emoteId >= lobbyData->emotes.size())
								printf("Received invalid emote! %u < %u\n", emoteId, lobbyData->emotes.size());
							m->emotes.back().id = emoteId;
							m->emotes.back().pos.x = startPos;
							pos += EMOTE_SIZE;
							startPos = pos;
							for (auto &g : m->text)
								g.pos.y = (g.realSize.y - EMOTE_SIZE) / 2;
						}
					} else if (skip) {
						if ((c & 0b11000000) == 0x80) {
							skip--;
							token += c;
						} else
							skip = 0;
						word += c;
						if (skip != 0)
							continue;
						lastTokenSize = token.size();
						wordPos += this->_getTextSize(UTF8Decode(token)[0]);
					} else if (c == 1) {
						line += word;
						pos += wordPos;
						wordPos = 0;
						word.clear();
						pushText();
						emoteId = 0;
						emoteCtr = 2;
						continue;
					} else if (c == '\n') {
						line += word;
						pos += wordPos;
						word.clear();
						wordPos = 0;
						nextLine();
						startPos = 0;
						continue;
					} else if (c >= 0x80) {
						skip = c >= 0xC0;
						skip += c >= 0xE0;
						skip += c >= 0xF0;
						token.clear();
						token += c;
						word += c;
						continue;
					} else if (isspace(c)) {
						if (word.empty()) {
							if (pos == 0)
								continue;
						} else {
							line += word;
							pos += wordPos;
							word.clear();
							wordPos = 0;
						}
						line += ' ';
						lastTokenSize = 1;
						pos += this->_getTextSize(' ');
					} else {
						lastTokenSize = 1;
						word += c;
						wordPos += this->_getTextSize(c);
					}
					if (pos + wordPos > MAX_LINE_SIZE) {
						if (pos == 0) {
							line = word.substr(0, word.size() - lastTokenSize);
							word.erase(word.begin(), word.end() - lastTokenSize);
							wordPos = this->_getTextSize(UTF8Decode(word)[0]);
						}
						nextLine();
						startPos = 0;
					}
				}
				line += word;
				pushText();
				if (preserveScrollAnchor) {
					generatedHeight += getLineHeight(*m);
					this->_chatOffset += generatedHeight;
					remaining += generatedHeight;
				}
				msg.preserveScrollAnchor = false;
				msg.lazy_message.reset();
			}

			int maxSize = msg.emotes.empty() ? 0 : EMOTE_SIZE;

			// msg.farUp = false;
			bool farDown = true;
			for (auto &text : msg.text) {
				if (remaining <= text.realSize.y - text.pos.y) {
					auto p = pos;

					if (!remaining)
						p += text.pos;
					else
						p.y += min(0, text.pos.y + static_cast<int>(remaining));
					this->_updateMessageSprite(p, remaining < -text.pos.y ? 0 : remaining + text.pos.y, text.realSize, text.sprite, this->_chatSeat.tint.a);
					farDown = false;
				} else
					text.sprite.tint.a = 0;
				maxSize = max(maxSize, text.realSize.y);
			}
			for (auto &emote : msg.emotes) {
				emote.offset = pos;
				emote.cutRemain = remaining;
			}
			if (remaining <= EMOTE_SIZE && !msg.emotes.empty())
				farDown = false;
			if (remaining > maxSize)
				remaining -= maxSize;
			else {
				pos.y -= maxSize - remaining;
				remaining = 0;
			}

			if (farDown)
				continue;
			for (auto &text : msg.text) {
				//SokuLib::SpriteEx s;
				//auto handle = text.sprite.texture.releaseHandle();

				//text.sprite.texture.setHandle(handle, text.sprite.texture.getSize());
				//s.setTexture(
				//	handle,
				//	text.sprite.rect.left,
				//	text.sprite.rect.top,
				//	text.sprite.rect.width,
				//	text.sprite.rect.height,
				//	0, 0
				//);
				//s.loadTransform();
				//s.translate(text.sprite.getPosition().x, text.sprite.getPosition().y, 0);
				//s.saveTransform();
				//for (auto &c : s.vertices)
				//	c.color = text.sprite.tint;
				//reinterpret_cast<void(__fastcall*)(int, int, int)>(0x404b80)(0x896b4c, 0, 2);
				//s.render();
				//reinterpret_cast<void(__fastcall*)(int, int, int)>(0x404b80)(0x896b4c, 0, 1);
				text.sprite.draw();
			}
			for (auto &emote : msg.emotes) {
				auto &emoteObj = lobbyData->emotes[emote.id < lobbyData->emotes.size() ? emote.id : 0];
				auto pos = emote.pos + emote.offset;

				emoteObj.sprite.tint.a = this->_chatSeat.tint.a;
				emoteObj.sprite.rect.top = 0;
				emoteObj.sprite.rect.height = EMOTE_SIZE - emote.cutRemain;
				pos.y -= emoteObj.sprite.rect.height;
				if (pos.y < 3) {
					emoteObj.sprite.rect.height -= 3 - pos.y;
					emoteObj.sprite.rect.top = 3 - pos.y;
					pos.y = 3;
				}
				emoteObj.sprite.setSize({EMOTE_SIZE, static_cast<unsigned int>(emoteObj.sprite.rect.height)});
				emoteObj.sprite.setPosition(pos);
				emoteObj.sprite.draw();
			}
		}

		if (this->_chatMessages.size() > maxChatMessages) {
			// Move those very old message into tmpChatMessages, so that they will be destructed with tmpChatMessages,
			// after the mutex is unlocked.
			// As a result, some D3D9 operations which might block will run outside the lock of _chatMessages.
			auto index = this->_chatMessages.end();
			size_t toRemoveCount = this->_chatMessages.size() - maxChatMessages;
			for (size_t i = 0; i < toRemoveCount; i++)
				index--;
			chatMessagesToRemove.splice(chatMessagesToRemove.end(), this->_chatMessages, index, this->_chatMessages.end());
		}
	}
	if (this->_editingText) {
		this->_renderPrivateMessageCompletions();
		for (auto &sprite : this->_textSprite) {
			//SokuLib::SpriteEx s;
			//auto handle = sprite.texture.releaseHandle();
	
			//sprite.texture.setHandle(handle, sprite.texture.getSize());
			//s.setTexture(
			//	handle,
			//	sprite.rect.left,
			//	sprite.rect.top,
			//	sprite.rect.width,
			//	sprite.rect.height,
			//	0, 0
			//);
			//s.loadTransform();
			//s.translate(sprite.getPosition().x, sprite.getPosition().y, 0);
			//s.saveTransform();
			//for (auto &c : s.vertices)
			//	c.color = sprite.tint;
			//reinterpret_cast<void(__fastcall*)(int, int, int)>(0x404b80)(0x896b4c, 0, 2);
			//s.render();
			//reinterpret_cast<void(__fastcall*)(int, int, int)>(0x404b80)(0x896b4c, 0, 1);
			sprite.draw();
		}
		this->_textCursor.draw();
	}
	if (this->_emotePickerOpen)
		this->_renderEmotePicker();
	if (this->_quickMessageMenuOpen)
		this->_renderQuickMessageMenu();
	if (this->_chatPopupModeTimer)
		this->_renderChatPopupMode();
	this->_renderBattleChatHint();
	if (!this->_inLobbyRender)
		this->_renderShortcuts();
}

void InLobbyMenu::_renderEmotePicker()
{
	if (this->_emotePickerOrder.empty())
		return;

	constexpr int cellSize = 38;
	constexpr int panelY = 136;
	constexpr int padding = 8;
	constexpr int panelWidth = padding * 2 + EMOTE_PICKER_COLUMNS * cellSize;
	constexpr int panelHeight = padding * 2 + EMOTE_PICKER_ROWS * cellSize + 24;
	constexpr int panelX = (640 - panelWidth) / 2;
	SokuLib::DrawUtils::RectangleShape panel;
	SokuLib::DrawUtils::RectangleShape selection;

	panel.setPosition({panelX, panelY});
	panel.setSize({panelWidth, panelHeight});
	panel.setBorderColor(SokuLib::Color{0x80, 0x88, 0x98, 0xFF});
	panel.setFillColor(SokuLib::Color{0x12, 0x16, 0x20, 0xE8});
	panel.draw();

	const unsigned first = 0;
	const unsigned last = static_cast<unsigned>(this->_emotePickerOrder.size() - 1);
	const unsigned pageStart = first + ((this->_emotePickerSelection - first) / EMOTE_PICKER_PAGE_SIZE) * EMOTE_PICKER_PAGE_SIZE;
	const unsigned pageEnd = min(last, pageStart + EMOTE_PICKER_PAGE_SIZE - 1);

	for (unsigned i = pageStart; i <= pageEnd; i++) {
		auto &emote = lobbyData->emotes[this->_emotePickerOrder[i]];
		unsigned cell = i - pageStart;
		SokuLib::Vector2i pos{
			panelX + padding + static_cast<int>(cell % EMOTE_PICKER_COLUMNS) * cellSize + 3,
			panelY + padding + static_cast<int>(cell / EMOTE_PICKER_COLUMNS) * cellSize + 3
		};

		emote.sprite.rect.left = 0;
		emote.sprite.rect.top = 0;
		emote.sprite.rect.width = EMOTE_SIZE;
		emote.sprite.rect.height = EMOTE_SIZE;
		emote.sprite.setSize({EMOTE_SIZE, EMOTE_SIZE});
		emote.sprite.setPosition(pos);
		emote.sprite.tint = lobbyData->isLocked(emote)
			? SokuLib::Color{0x70, 0x70, 0x70, 0xA0}
			: SokuLib::Color::White;
		emote.sprite.draw();
	}

	unsigned selectedCell = this->_emotePickerSelection - pageStart;
	selection.setPosition({
		panelX + padding + static_cast<int>(selectedCell % EMOTE_PICKER_COLUMNS) * cellSize,
		panelY + padding + static_cast<int>(selectedCell / EMOTE_PICKER_COLUMNS) * cellSize
	});
	selection.setSize({cellSize, cellSize});
	auto &selected = lobbyData->emotes[this->_emotePickerOrder[this->_emotePickerSelection]];
	selection.setBorderColor(lobbyData->isLocked(selected)
		? SokuLib::Color{0xB0, 0x58, 0x58, 0xFF}
		: SokuLib::Color{0x78, 0xB8, 0xD0, 0xFF});
	selection.setFillColor(SokuLib::Color{0, 0, 0, 0});
	selection.draw();

	std::ostringstream label;
	label << (selected.alias.empty() ? "(no alias)" : ":" + selected.alias.front() + ":")
		<< (lobbyData->isLocked(selected) ? "  [locked]" : "")
		<< "    " << ((pageStart - first) / EMOTE_PICKER_PAGE_SIZE + 1)
		<< "/" << ((last - first) / EMOTE_PICKER_PAGE_SIZE + 1);
	SokuLib::DrawUtils::Sprite text;

	text.texture.createFromText(label.str().c_str(), this->_chatFont, {panelWidth - padding * 2, 20});
	text.rect.width = text.texture.getSize().x;
	text.rect.height = text.texture.getSize().y;
	text.setSize(text.texture.getSize());
	text.setPosition({panelX + padding, panelY + padding + EMOTE_PICKER_ROWS * cellSize + 2});
	text.draw();
}

void InLobbyMenu::_renderQuickMessageMenu()
{
	if (!this->_quickMessageSpritesReady) this->_initQuickMessageSprites();
	constexpr int panelX = 132;
	constexpr int panelY = 82;
	constexpr int panelWidth = 376;
	constexpr int panelHeight = 303;
	constexpr int padding = 12;
	SokuLib::DrawUtils::RectangleShape panel;

	panel.setPosition({panelX, panelY});
	panel.setSize({panelWidth, panelHeight});
	panel.setBorderColor(SokuLib::Color{0x80, 0x88, 0x98, 0xFF});
	panel.setFillColor(SokuLib::Color{0x12, 0x16, 0x20, 0xE8});
	panel.draw();
	if (this->_shortcuts.visible) {
		SokuLib::DrawUtils::RectangleShape highlight;
		highlight.setPosition({panelX + 6, panelY + 8 + static_cast<int>(this->_shortcutQuickSelection) * 31});
		highlight.setSize({panelWidth - 12, 26});
		highlight.setFillColor(SokuLib::Color{0x45, 0x62, 0x88, 0xD8});
		highlight.draw();
	}
	for (unsigned i = 0; i < 9; i++) {
		if (!this->_quickMessageSprites[i].texture.hasTexture()) continue;
		this->_quickMessageSprites[i].tint = quickMessages[i].empty() ?
			SokuLib::Color{0x80, 0x80, 0x80, 0xFF} : SokuLib::Color::White;
		this->_quickMessageSprites[i].setPosition({
			panelX + padding,
			panelY + padding + static_cast<int>(i) * 31
		});
		this->_quickMessageSprites[i].draw();
	}
}

void InLobbyMenu::_renderChatPopupMode()
{
	if (!this->_chatPopupModeSpritesReady) this->_initChatPopupModeSprites();
	auto &text = this->_chatPopupModeSprites[chatPopupMode];
	if (!text.texture.hasTexture()) return;
	unsigned char alpha = this->_chatPopupModeTimer > 30 ? 255 : static_cast<unsigned char>(this->_chatPopupModeTimer * 255 / 30);
	constexpr int width = 316;
	constexpr int height = 42;
	constexpr int x = (640 - width) / 2;
	constexpr int y = 28;
	SokuLib::DrawUtils::RectangleShape panel;

	panel.setPosition({x, y});
	panel.setSize({width, height});
	panel.setBorderColor(SokuLib::Color{0x78, 0x80, 0x90, alpha});
	panel.setFillColor(SokuLib::Color{0x12, 0x16, 0x20, static_cast<unsigned char>(alpha * 0.9f)});
	panel.draw();
	text.tint = SokuLib::Color{0xFF, 0xFF, 0xFF, alpha};
	text.setPosition({x + 8, y + 7});
	text.draw();
}

bool InLobbyMenu::isInputing()
{
	return this->_editingText || this->_emotePickerOpen || this->_quickMessageMenuOpen || this->_shortcuts.visible;
}

bool InLobbyMenu::isShortcutPanelOpen() const
{
	return this->_shortcuts.visible;
}

bool InLobbyMenu::usesPickerNavigation() const
{
	return this->_emotePickerOpen && !this->_shortcuts.visible;
}

void InLobbyMenu::routePendingHotkeys()
{
	if (GetForegroundWindow() != SokuLib::window)
		return;
	std::lock_guard<std::mutex> lock(this->keyTimersMutex);
	if (this->_shortcuts.visible && SokuLib::sceneId == SokuLib::SCENE_TITLE && SokuLib::newSceneId != SokuLib::SCENE_TITLE) {
		this->_shortcuts.hide();
		this->_shortcutOptionsBack = false;
		this->_syncShortcutPage();
		if (inputBoxShown && this->_shortcuts.currentPage() == LobbyShortcuts::Page::Options)
			closeInputDialog();
	}
	this->_processHotkeyEvents();
}

void InLobbyMenu::_setEscapeSource(bool &source, uint64_t &generation, bool down, bool mapped)
{
	if (source == down)
		return;
	source = down;
	if (!down)
		return;
	generation = ++this->_nextEscapeGeneration;
	auto owner = mapped ? EscapeOwner::MOD_UI : this->_classifyEscapeOwner();
	if (!mapped) {
		this->_keyboardEscapeOwner = owner;
		this->_keyboardEscapeScene = SokuLib::sceneId;
	}
	this->_hotkeyEvents.push_back({VK_ESCAPE, true, mapped, generation, owner, SokuLib::sceneId});
}

void InLobbyMenu::_completePrivateMessageRecipient()
{
	std::lock_guard<std::mutex> textLock(this->_textMutex);
	size_t targetStart;
	size_t targetEnd;
	bool appendSpace;
	if (!this->_getPlayerCompletionTarget(targetStart, targetEnd, appendSpace)) {
		this->_commandTabCycleArmed = false;
		this->_privateMessageCompletions.clear();
		this->_privateMessageCompletionTimer = 0;
		playSound(0x29);
		return;
	}
	if (this->_privateMessageCompletions.empty())
		this->_refreshPrivateMessageCompletions();
	if (this->_privateMessageCompletions.empty()) {
		this->_commandTabCycleArmed = false;
		this->_privateMessageCompletionTimer = 0;
		playSound(0x29);
		return;
	}
	const bool commandCompletion = this->_privateMessageCompletions[this->_privateMessageCompletionIndex].command;
	if (commandCompletion && this->_commandTabCycleArmed) {
		this->_privateMessageCompletionIndex = (this->_privateMessageCompletionIndex + 1) % this->_privateMessageCompletions.size();
		constexpr unsigned visibleCompletions = 10;
		if (this->_privateMessageCompletionIndex < this->_privateMessageCompletionScroll)
			this->_privateMessageCompletionScroll = this->_privateMessageCompletionIndex;
		else if (this->_privateMessageCompletionIndex >= this->_privateMessageCompletionScroll + visibleCompletions)
			this->_privateMessageCompletionScroll = this->_privateMessageCompletionIndex - visibleCompletions + 1;
	}
	this->_rememberCurrentPlayerCompletion();
	this->_applyPrivateMessageCompletion();
	this->_commandTabCycleArmed = commandCompletion;
	if (!commandCompletion) {
		this->_privateMessageCompletions.clear();
		this->_privateMessageCompletionTimer = 0;
	}
	playSound(0x27);
}

bool InLobbyMenu::_getPlayerCompletionTarget(size_t &targetStart, size_t &targetEnd, bool &appendSpace) const
{
	if (this->_buffer.empty())
		return false;
	std::wstring text(this->_buffer.begin(), this->_buffer.end() - 1);
	struct CommandPrefix {
		const wchar_t *text;
		bool appendSpace;
	};
	static constexpr CommandPrefix prefixes[] = {
		{L"/msg ", true},
		{L"/report ", true},
		{L"/join ", false},
		{L"/tp ", false},
		{L"/rating ", false},
		{L"/block ", false},
		{L"/unblock ", false},
	};
	for (const auto &prefix : prefixes) {
		targetStart = wcslen(prefix.text);
		if (text.compare(0, targetStart, prefix.text) != 0)
			continue;
		bool escaped = false;
		for (targetEnd = targetStart; targetEnd < text.size(); targetEnd++) {
			if (escaped) {
				escaped = false;
				continue;
			}
			if (text[targetEnd] == L'\\') {
				escaped = true;
				continue;
			}
			if (iswspace(text[targetEnd]))
				break;
		}
		// A report containing more text without an explicit @name is the
		// reason-only form, not a player completion target.
		if (
			wcscmp(prefix.text, L"/report ") == 0 &&
			targetEnd < text.size() &&
			(targetStart >= text.size() || text[targetStart] != L'@')
		)
			return false;
		appendSpace = prefix.appendSpace;
		return this->_textCursorPosIndex >= static_cast<int>(targetStart);
	}
	if (!text.empty() && text.front() == L'/' && text.find_first_of(L" \t\r\n", 1) == std::wstring::npos) {
		targetStart = 1;
		targetEnd = text.size();
		appendSpace = false;
		return this->_textCursorPosIndex >= 1 && this->_textCursorPosIndex <= static_cast<int>(targetEnd);
	}
	return false;
}

void InLobbyMenu::_refreshPrivateMessageCompletions()
{
	this->_commandTabCycleArmed = false;
	size_t targetStart;
	size_t targetEnd;
	bool appendSpace;
	if (!this->_getPlayerCompletionTarget(targetStart, targetEnd, appendSpace) || this->_textCursorPosIndex > static_cast<int>(targetEnd)) {
		this->_privateMessageCompletions.clear();
		this->_privateMessageCompletionTimer = 0;
		return;
	}
	std::wstring text(this->_buffer.begin(), this->_buffer.end() - 1);
	const bool commandCompletion = targetStart == 1 && !text.empty() && text.front() == L'/';
	const bool unblockCommand = text.compare(0, wcslen(L"/unblock "), L"/unblock ") == 0;
	std::optional<RecentOpponent> recentOpponent;
	{
		std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
		recentOpponent = this->_recentOpponent;
	}
	const size_t recentSelectionLimit = recentOpponent ? 2 : 3;
	std::wstring query = text.substr(targetStart, targetEnd - targetStart);
	if (!query.empty() && query.front() == L'@')
		query.erase(query.begin());
	std::transform(query.begin(), query.end(), query.begin(), towlower);
	auto fuzzyMatch = [](const std::wstring &value, const std::wstring &needle) {
		auto next = needle.begin();
		for (wchar_t chr : value)
			if (next != needle.end() && chr == *next)
				next++;
		return next == needle.end();
	};
	this->_privateMessageCompletions.clear();
	if (commandCompletion) {
		static constexpr const wchar_t *commands[]{
			L"help", L"join", L"list", L"msg", L"report", L"tp", L"rating", L"block", L"blocklist", L"unblock"
		};
		for (const auto *command : commands) {
			std::wstring name = command;
			auto lowered = name;
			std::transform(lowered.begin(), lowered.end(), lowered.begin(), towlower);
			if (!query.empty() && lowered.compare(0, query.size(), query) != 0)
				continue;
			this->_privateMessageCompletions.push_back({0, std::move(name), false, true, -1, {}});
		}
	} else if (unblockCommand) {
		for (const auto &blockedName : Blocklist::list()) {
			std::wstring name;
			try {
				name = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(ClientNames::displayName(blockedName));
			} catch (...) {
				continue;
			}
			std::wstring lowered = name;
			std::transform(lowered.begin(), lowered.end(), lowered.begin(), towlower);
			if (!query.empty() && !fuzzyMatch(lowered, query))
				continue;
			int recentSelectionRank = -1;
			for (size_t i = 0; i < this->_recentPlayerSelections.size() && i < recentSelectionLimit; i++)
				if (this->_recentPlayerSelections[i].playerName == blockedName) {
					recentSelectionRank = static_cast<int>(i);
					break;
				}
			this->_privateMessageCompletions.push_back({0, std::move(name), false, false, recentSelectionRank, {}});
		}
	} else {
		auto me = this->_connection->getMe();
		if (recentOpponent && recentOpponent->playerId && !recentOpponent->playerName.empty()) {
			try {
				auto name = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(ClientNames::displayName(recentOpponent->playerName));
				auto lowered = name;
				std::transform(lowered.begin(), lowered.end(), lowered.begin(), towlower);
				auto idText = std::to_wstring(recentOpponent->playerId);
				if (query.empty() || fuzzyMatch(lowered, query) || idText.find(query) == 0) {
					int recentSelectionRank = -1;
					for (size_t i = 0; i < this->_recentPlayerSelections.size() && i < recentSelectionLimit; i++)
						if (
							this->_recentPlayerSelections[i].playerId == recentOpponent->playerId ||
							this->_recentPlayerSelections[i].playerName == recentOpponent->playerName
						) {
							recentSelectionRank = static_cast<int>(i);
							break;
						}
					this->_privateMessageCompletions.push_back({
						recentOpponent->playerId,
						std::move(name),
						true,
						false,
						recentSelectionRank,
						{}
					});
				}
			} catch (...) {
			}
		}
		for (const auto &[id, player] : this->_playersById) {
			if (!id || !player || player->name.empty() || (me && id == me->id) || (recentOpponent && id == recentOpponent->playerId))
				continue;
			std::wstring name;
			try {
				name = convertEncoding<char, wchar_t, UTF8Decode, UTF16Encode>(ClientNames::displayName(player->name));
			} catch (...) {
				continue;
			}
			std::wstring lowered = name;
			std::transform(lowered.begin(), lowered.end(), lowered.begin(), towlower);
			auto idText = std::to_wstring(id);
			if (!query.empty() && !fuzzyMatch(lowered, query) && idText.find(query) != 0)
				continue;
			int recentSelectionRank = -1;
			for (size_t i = 0; i < this->_recentPlayerSelections.size() && i < recentSelectionLimit; i++)
				if (
					this->_recentPlayerSelections[i].playerId == id ||
					this->_recentPlayerSelections[i].playerName == player->name
				) {
					recentSelectionRank = static_cast<int>(i);
					break;
				}
			this->_privateMessageCompletions.push_back({id, std::move(name), false, false, recentSelectionRank, {}});
		}
	}
	std::sort(this->_privateMessageCompletions.begin(), this->_privateMessageCompletions.end(), [&query](const auto &left, const auto &right) {
		if (left.recentSelectionRank != right.recentSelectionRank) {
			if (left.recentSelectionRank < 0)
				return false;
			if (right.recentSelectionRank < 0)
				return true;
			return left.recentSelectionRank < right.recentSelectionRank;
		}
		if (left.recentOpponent != right.recentOpponent)
			return left.recentOpponent;
		auto rank = [&query](const std::wstring &name) {
			std::wstring lowered = name;
			std::transform(lowered.begin(), lowered.end(), lowered.begin(), towlower);
			if (lowered.find(query) == 0)
				return 0;
			if (lowered.find(query) != std::wstring::npos)
				return 1;
			return 2;
		};
		auto leftRank = rank(left.playerName);
		auto rightRank = rank(right.playerName);
		return leftRank != rightRank ? leftRank < rightRank : left.playerName < right.playerName;
	});
	this->_privateMessageCompletionIndex = 0;
	this->_privateMessageCompletionScroll = 0;
	for (auto &entry : this->_privateMessageCompletions) {
		auto label = commandCompletion
			? L"/" + entry.playerName
			: unblockCommand ? entry.playerName : entry.playerName + L"  (#" + std::to_wstring(entry.playerId) + L")";
		if (entry.recentSelectionRank >= 0)
			label += chineseLanguage ? L"  [最近选择]" : L"  [Recent]";
		else if (entry.recentOpponent)
			label += chineseLanguage ? L"  [最近对手]" : L"  [Recent opponent]";
		int textureId = 0;
		SokuLib::Vector2i size;
		if (createTextTexture(textureId, label.c_str(), this->_textBubbleFont, {300, 22}, &size, true)) {
			entry.label.texture.setHandle(textureId, {300, 22});
			entry.label.rect = {0, 0, size.x, size.y};
			entry.label.setSize(size.to<unsigned>());
		}
	}
	this->_privateMessageCompletionTimer = this->_privateMessageCompletions.empty() ? 0 : 240;
}

void InLobbyMenu::_rememberCurrentPlayerCompletion()
{
	if (this->_privateMessageCompletions.empty())
		return;
	const auto &completion = this->_privateMessageCompletions[this->_privateMessageCompletionIndex];
	if (completion.command)
		return;
	std::string name;
	try {
		name = convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(completion.playerName);
	} catch (...) {
		return;
	}
	this->_recentPlayerSelections.erase(
		std::remove_if(
			this->_recentPlayerSelections.begin(),
			this->_recentPlayerSelections.end(),
			[&](const RecentPlayerSelection &entry) {
				return entry.playerName == name || (completion.playerId && entry.playerId == completion.playerId);
			}
		),
		this->_recentPlayerSelections.end()
	);
	this->_recentPlayerSelections.push_front({completion.playerId, std::move(name)});
	bool hasRecentOpponent = false;
	{
		std::lock_guard<std::mutex> lock(this->_recentOpponentMutex);
		hasRecentOpponent = this->_recentOpponent.has_value();
	}
	const size_t limit = hasRecentOpponent ? 2 : 3;
	while (this->_recentPlayerSelections.size() > limit)
		this->_recentPlayerSelections.pop_back();
	this->_saveRecentPlayerSelections();
}

void InLobbyMenu::_applyPrivateMessageCompletion()
{
	if (this->_privateMessageCompletions.empty())
		return;
	size_t targetStart;
	size_t targetEnd;
	bool appendSpace;
	if (!this->_getPlayerCompletionTarget(targetStart, targetEnd, appendSpace))
		return;
	const auto &completion = this->_privateMessageCompletions[this->_privateMessageCompletionIndex];
	std::wstring replacement;
	std::wstring currentText(this->_buffer.begin(), this->_buffer.end() - 1);
	if (completion.command) {
		replacement = completion.playerName;
	}
	else if (currentText.compare(0, wcslen(L"/unblock "), L"/unblock ") == 0) {
		for (wchar_t chr : completion.playerName) {
			if (chr == L'\\' || iswspace(chr))
				replacement += L'\\';
			replacement += chr;
		}
	}
	else if (currentText.compare(0, wcslen(L"/report "), L"/report ") == 0 ||
		(currentText.compare(0, wcslen(L"/rating "), L"/rating ") == 0 && completion.recentOpponent)) {
		replacement = L"@";
		for (wchar_t chr : completion.playerName) {
			if (chr == L'\\' || iswspace(chr))
				replacement += L'\\';
			replacement += chr;
		}
	} else
		replacement = std::to_wstring(completion.playerId);
	this->_buffer.erase(this->_buffer.begin() + targetStart, this->_buffer.begin() + targetEnd);
	this->_buffer.insert(this->_buffer.begin() + targetStart, replacement.begin(), replacement.end());
	auto newEnd = targetStart + replacement.size();
	if (appendSpace && (newEnd >= this->_buffer.size() - 1 || this->_buffer[newEnd] != L' '))
		this->_buffer.insert(this->_buffer.begin() + newEnd, L' ');
	this->_updateTextCursor(static_cast<int>(newEnd + appendSpace));
	this->_clearSelection();
	this->textChanged |= 1;
	this->_updateCompositionSprite();
	this->_privateMessageCompletionTimer = 240;
}

void InLobbyMenu::_renderPrivateMessageCompletions()
{
	if (!this->_privateMessageCompletionTimer || this->_privateMessageCompletions.empty())
		return;
	constexpr unsigned maxVisible = 10;
	constexpr int panelY = 202;
	auto first = min(this->_privateMessageCompletionScroll, static_cast<unsigned>(this->_privateMessageCompletions.size() - 1));
	auto count = min(maxVisible, static_cast<unsigned>(this->_privateMessageCompletions.size() - first));
	int height = 10 + static_cast<int>(count) * 24;
	SokuLib::DrawUtils::RectangleShape panel;
	panel.setPosition({292, panelY});
	panel.setSize({316, static_cast<unsigned>(height)});
	panel.setBorderColor(SokuLib::Color{0x7F, 0xA6, 0xD9, 0xFF});
	panel.setFillColor(SokuLib::Color{0x10, 0x18, 0x28, 0xEE});
	panel.draw();
	for (unsigned i = 0; i < count; i++) {
		auto index = first + i;
		auto &entry = this->_privateMessageCompletions[index];
		if (index == this->_privateMessageCompletionIndex) {
			SokuLib::DrawUtils::RectangleShape selected;
			selected.setPosition({296, panelY + 5 + static_cast<int>(i) * 24});
			selected.setSize({308, 22});
			selected.setFillColor(SokuLib::Color{0x45, 0x62, 0x88, 0xD8});
			selected.draw();
		}
		entry.label.setPosition({302, panelY + 6 + static_cast<int>(i) * 24});
		entry.label.draw();
	}
}

InLobbyMenu::EscapeOwner InLobbyMenu::_classifyEscapeOwner() const
{
	if (
		this->_board.open ||
		this->_editingText ||
		this->_shortcuts.visible ||
		this->_emotePickerOpen ||
		this->_quickMessageMenuOpen ||
		(this->_hostlist && SokuLib::sceneId == SokuLib::SCENE_TITLE && SokuLib::newSceneId == SokuLib::SCENE_TITLE)
	)
		return EscapeOwner::MOD_UI;
	if (std::any_of(this->_hotkeyEvents.begin(), this->_hotkeyEvents.end(), [](const HotkeyEvent &event) {
		return event.pressed && (event.key == VK_F1 || event.key == VK_F2);
	}))
		return EscapeOwner::MOD_UI;
	if (SokuLib::sceneId == SokuLib::SCENE_TITLE && SokuLib::newSceneId == SokuLib::SCENE_TITLE)
		return EscapeOwner::LOBBY;
	return EscapeOwner::NATIVE_GAME;
}

void InLobbyMenu::_consumeEscape(const HotkeyEvent &event)
{
	if (!event.mapped)
		this->_consumedKeyboardEscapeGeneration = event.escapeGeneration;
}

void InLobbyMenu::onWindowKeyEvent(unsigned key, bool pressed, bool repeated)
{
	if (key != VK_ESCAPE && key != VK_F1 && key != VK_F2)
		return;
	std::lock_guard<std::mutex> lock(this->keyTimersMutex);
	if (key == VK_ESCAPE) {
		this->_setEscapeSource(
			this->_keyboardEscapeDown,
			this->_keyboardEscapeGeneration,
			pressed,
			false
		);
		return;
	}
	if (pressed && !repeated)
		this->_hotkeyEvents.push_back({key, true, false, 0, EscapeOwner::NATIVE_GAME, SokuLib::sceneId});
}

void InLobbyMenu::onInputFocusLost()
{
	std::lock_guard<std::mutex> lock(this->keyTimersMutex);
	this->_battleChatHolding = false;
	this->_battleChatHintUntil = {};
	this->_keyboardEscapeDown = false;
	this->_mappedEscapeDown = false;
	this->_hotkeyEvents.clear();
	this->_shortcutInput = {};
	this->_shortcutOptionsBack = false;
	memset(this->keysPressed, 0, sizeof(this->keysPressed));
}

void InLobbyMenu::setMappedEscapeDown(bool down)
{
	std::lock_guard<std::mutex> lock(this->keyTimersMutex);
	if (this->_mappedEscapeDown == down)
		return;
	this->_mappedEscapeDown = down;
	if (!down)
		return;

	// B/X only becomes Back while a lobby panel owns the controls.
	if (!this->_emotePickerOpen && !this->_shortcuts.visible && !_board.open) {
		this->_mappedEscapeGeneration = 0;
		return;
	}
	this->_mappedEscapeGeneration = ++this->_nextEscapeGeneration;
	this->_hotkeyEvents.push_back({VK_ESCAPE, true, true, this->_mappedEscapeGeneration, EscapeOwner::MOD_UI, SokuLib::sceneId});
}

bool InLobbyMenu::filterNativeEscape(bool pressed)
{
	if (!pressed)
		return false;
	std::lock_guard<std::mutex> lock(this->keyTimersMutex);
	if (
		this->_keyboardEscapeGeneration && (
			this->_keyboardEscapeOwner != EscapeOwner::NATIVE_GAME ||
			SokuLib::sceneId != this->_keyboardEscapeScene ||
			SokuLib::newSceneId != this->_keyboardEscapeScene
		)
	) {
		if (this->_keyboardEscapeGeneration)
			this->_consumedKeyboardEscapeGeneration = this->_keyboardEscapeGeneration;
		return false;
	}
	if (!this->_keyboardEscapeGeneration && this->_classifyEscapeOwner() != EscapeOwner::NATIVE_GAME)
		return false;
	if (
		this->_keyboardEscapeGeneration && (
			this->_consumedKeyboardEscapeGeneration == this->_keyboardEscapeGeneration ||
			this->_nativeKeyboardEscapeGeneration == this->_keyboardEscapeGeneration
		)
	)
		return false;
	this->_nativeKeyboardEscapeGeneration = this->_keyboardEscapeGeneration;
	return true;
}

void InLobbyMenu::_updateMessageSprite(SokuLib::Vector2i pos, unsigned int remaining, SokuLib::Vector2i realSize, SokuLib::DrawUtils::Sprite &sprite, unsigned char alpha)
{
	sprite.tint.a = alpha;
	sprite.rect.top = 0;
	sprite.rect.width = realSize.x;
	sprite.rect.height = realSize.y - remaining;
	pos.y -= sprite.rect.height;
	if (pos.y < 3) {
		sprite.rect.height -= 3 - pos.y;
		sprite.rect.top = 3 - pos.y;
		pos.y = 3;
	}
	sprite.setSize({
		static_cast<unsigned int>(sprite.rect.width),
		static_cast<unsigned int>(sprite.rect.height)
	});
	sprite.setPosition(pos);
}

void InLobbyMenu::_renderMachineOverlay()
{
	// The enlarged cabinet has transparent corners. Cover the whole viewport,
	// including fractional edge pixels, before rendering the inset screen.
	SokuLib::DrawUtils::RectangleShape backing;
	backing.setPosition({-2, -2});
	backing.setSize({644, 484});
	const SokuLib::Color walnut{48, 29, 33, 255};
	backing.setFillColor(walnut);
	backing.setBorderColor(walnut);
	backing.draw();
	_hostlist->render();
	auto &skin = _currentMachine->skin;
	const bool plain = skin.plainTexture.hasTexture() && skin.plainTexture.getSize() == skin.overlay.texture.getSize();
	if (plain) skin.overlay.texture.swap(skin.plainTexture);
	skin.overlay.draw();
	if (plain) skin.overlay.texture.swap(skin.plainTexture);
}



constexpr uint8_t VN[16] = {
	0x46, 0xC9, 0x67, 0xC8,
	0xAC, 0xF2, 0x44, 0x4D,
	0xB8, 0xB1, 0xEC, 0xEE,
	0xD4, 0xD5, 0x40, 0x4A
};
constexpr uint8_t SR_SWR[16] = {
	0x64, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t VN_SWR[16] = {
	0x6E, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GR_SWR[16] = {
	0x69, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GRCN_SWR[16] = {
	0x6A, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GR6_SWR[16] = {
	0x6B, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GRCN6_SWR[16] = {
	0x6C, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
const uint8_t *versions[] = {
	VN,
	SR_SWR,
	VN_SWR,
	GR_SWR,
	GRCN_SWR,
	GR6_SWR,
	GRCN6_SWR,
};
const char * const versionNames[] = { "-SWR", "+SR", "Vanilla", "+GR", "+GR-62FPS", "+GR0.6", "+GR0.6-62FPS" };

void InLobbyMenu::_startHosting()
{
	auto ranked = this->_connection->getMe()->settings.hostPref & Lobbies::HOSTPREF_PREFER_RANKED;

	const bool allowSpectatorsForThisHost = allowSpectators;
	_hostRegistrations.cancel();
	this->_parent->setupHost(hostPort, allowSpectatorsForThisHost);
	if (!allowSpectatorsForThisHost)
		return;
	// Capture game/profile/configuration data on the game thread.
	HostRegistration job;
	job.port = hostPort;
	job.url = hostlistUrl;
	job.reportToKonni = reportToKonni;
	job.chinese = chineseLanguage;
	th123intl::ConvertCodePage(th123intl::GetTextCodePage(), SokuLib::profile1.name.operator std::string(), CP_UTF8, job.profileName);
	std::string name = "+???";
	for (int i = 0; i < sizeof(versionNames) / sizeof(*versionNames); i++) {
		if (memcmp(versions[i], (unsigned char *)0x858B80, 16) == 0) {
			name = versionNames[i];
			break;
		}
	}
	job.message = "[" + name + "] SokuLobbies " + std::string(modVersion) + ": Waiting in " + _roomName + " | " + (ranked ? "ranked" : "casual");
	if (!_konniThread.joinable())
		_konniThread = std::thread(&InLobbyMenu::_runWorker, this, &InLobbyMenu::_konniRegistrationLoop, "Konni registration");
	if (!_hostThread.joinable())
		_hostThread = std::thread(&InLobbyMenu::_runWorker, this, &InLobbyMenu::_hostRegistrationLoop, "host registration");
	_hostRegistrations.replace(std::move(job));
}

void InLobbyMenu::_hostRegistrationLoop()
{
	while (auto task = _hostRegistrations.take()) {
		auto &job = task->value;
		auto *running = task->running.get();
		runClientWorker([&] {
			std::string host;
			try { host = getMyIp(running); }
			catch (const std::exception &e) {
				if (*running) _addMessageToList(0xFF0000, 0, localizeLobbyMessage(std::string("Failed to get public IP: ") + e.what()));
				return;
			}
			if (!*running) return;
			auto port = job.port;
			const auto separator = host.find(':');
			if (separator != std::string::npos) {
				try { port = static_cast<unsigned short>(std::stoul(host.substr(separator + 1))); }
				catch (const std::exception &e) { puts(e.what()); }
				host.resize(separator);
			}
			nlohmann::json data = {{"profile_name", job.profileName}, {"message", job.message}, {"host", host}, {"port", port}, {"publish_konni", job.reportToKonni}};
			const std::string payload = data.dump();
			auto legacyData = data;
			legacyData.erase("publish_konni");
			const auto konniPayload = legacyData.dump();
			try {
				bool ownHostlist = job.url == "http://43.136.23.115:5500/games";
#ifdef SOKU_SPECTATOR_TEST_CLIENT
				ownHostlist = ownHostlist || job.url == "http://43.136.23.115:5504/games";
#endif
				const auto response = lobbyData->httpRequest(job.url, "PUT",
					job.url == "https://konni.delthas.fr/games" ? konniPayload : payload, 20000L, false, running,
					ownHostlist ? "a4e9c701d83b4f2695ac7e1d0b38f642" : "");
				// Explicit acknowledgement delegates publishing. A failed/ambiguous
				// registration must not race a second PUT to a different registrar.
				if (*running && job.reportToKonni && job.url != "https://konni.delthas.fr/games" &&
					!hostlistManagesKonni(response))
					_hostRegistrations.konni.replace(KonniRegistration{konniPayload, task->running});
				if (*running) _addMessageToList(0x00FF00, 0, "Broadcast to hostlist successful");
			} catch (const std::exception &e) {
				if (!*running) return;
				std::string error = e.what();
				if (!job.chinese)
					_addMessageToList(0xFF0000, 0, "Hostlist error: " + error);
				else if (error.find("HTTP 400") != std::string::npos && error.find("couldn't connect to host") != std::string::npos)
					_addMessageToList(0xFF0000, 0, "创建连接失败：请确认你已经使用 swarm 建立主机，有疑问可查看 wiki.514.live网站联机教程。");
				else _addMessageToList(0xFF0000, 0, "创建连接失败：" + error);
			}
		}, [this, &job, running](const char *reason) {
			fprintf(stderr, "Hostlist worker failed: %s\n", reason);
			if (*running) _addMessageToList(0xFF0000, 0, job.chinese ? "创建连接失败，请重试。" : "Host registration failed; please retry.");
		}, [] {});
	}
}

void InLobbyMenu::_konniRegistrationLoop()
{
	while (auto task = _hostRegistrations.konni.take()) {
		auto *running = task->running.get();
		for (unsigned attempt = 0; attempt < 3 && *running && *task->value.hostRunning; ++attempt) {
			try {
				lobbyData->httpRequest("https://konni.delthas.fr/games", "PUT", task->value.payload, 10000L, false, running);
				break;
			} catch (const std::exception &error) {
				if (!*running || !*task->value.hostRunning) break;
				printf("Konni registration attempt %u/3 failed: %s\n", attempt + 1, error.what());
			}
			// Bound retries and allow the usual host/room cancellation to wake
			// promptly even while the configured hostlist is still awaiting HTTP.
			if (attempt < 2)
				for (unsigned tick = 0; tick < (attempt + 1) * 10 && *running && *task->value.hostRunning; ++tick)
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}
}

void InLobbyMenu::addString(wchar_t *str, size_t size)
{
	std::unique_lock<std::mutex> textLock(this->_textMutex);
	const size_t contentSize = this->_buffer.empty() ? 0 : this->_buffer.size() - 1;
	const size_t available = contentSize < CHAT_CHARACTER_LIMIT - 1 ? CHAT_CHARACTER_LIMIT - 1 - contentSize : 0;

	size = (std::min)(size, available);
	if (size && IS_HIGH_SURROGATE(str[size - 1]))
		size--;
	if (!size) {
		playSound(0x29);
		textLock.unlock();
		return;
	}
	this->_buffer.insert(this->_buffer.begin() + this->_textCursorPosIndex, str, str + size);
	this->_updateTextCursor(this->_textCursorPosIndex + size);
	this->textChanged |= 1;
	playSound(0x27);
	textLock.unlock();
}

void InLobbyMenu::_updateCompositionSprite()
{
	if (this->textChanged & 1) {
		int ret = 0;
		SokuLib::Vector2i textureSize = BOX_TEXTURE_SIZE;
		D3DCAPS9 caps{};
		const int visibleWidth = this->_textSprite[0].rect.width;
		const int textWidth = getTextSize(this->_buffer.data(), this->_chatFont, BOX_TEXTURE_SIZE).x;

		if (SokuLib::pd3dDev && SUCCEEDED(SokuLib::pd3dDev->GetDeviceCaps(&caps)))
			textureSize.x = (std::min)(textureSize.x, static_cast<int>(caps.MaxTextureWidth));
		textureSize.x = (std::min)(textureSize.x, (std::max)(visibleWidth, textWidth + 8));
		if (createTextTexture(ret, this->_buffer.data(), this->_chatFont, textureSize, nullptr))
			this->_textSprite[0].texture.setHandle(ret, textureSize.to<unsigned>());
		else
			puts("Error creating text texture");
	}
	this->textChanged = false;
}

int InLobbyMenu::_getTextSize(unsigned int i)
{
	auto it = this->_textSize.find(i);

	if (it != this->_textSize.end())
		return it->second;

	int size = getTextSize(UTF16Encode(std::basic_string<unsigned>(&i, &i + 1)).c_str(), this->_chatFont, {32, 20}).x;

	this->_textSize[i] = size;
	return size;
}

InLobbyMenu::ArcadeMachine::ArcadeMachine(unsigned id, SokuLib::Vector2i pos, LobbyData::ArcadeAnimation *currentAnim, LobbyData::ArcadeSkin &skin):
	id(id),
	pos(pos),
	currentAnim(currentAnim),
	skin(skin)
{
}

InLobbyMenu::ArcadeMachine::ArcadeMachine(const InLobbyMenu::ArcadeMachine &):
	skin(*(LobbyData::ArcadeSkin*)nullptr)
{
	puts("ArcadeMachine(const InLobbyMenu::ArcadeMachine &)");
	assert(false);
}

InLobbyMenu::ElevatorMachine::ElevatorMachine(unsigned id, SokuLib::Vector2i pos, LobbyData::ElevatorPlacement &links, LobbyData::ElevatorSkin &skin):
	id(id),
	pos(pos),
	skin(skin),
	links(links)
{
}

InLobbyMenu::ElevatorMachine::ElevatorMachine(const InLobbyMenu::ElevatorMachine &):
	skin(*(LobbyData::ElevatorSkin*)nullptr),
	links(*(LobbyData::ElevatorPlacement *)nullptr)
{
	puts("ElevatorMachine(const InLobbyMenu::ElevatorMachine &)");
	assert(false);
}
