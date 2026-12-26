#ifdef __linux__
#include "Server.hpp"
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace {
// Private SOCK_SEQPACKET channel, never a client protocol. Bump for every
// state layout/semantic change, including changes to embedded value types.
constexpr unsigned schema = 1;
constexpr size_t maxHandles = 250;
constexpr size_t maxBytes = 32 * 1024 * 1024;
void check(bool ok) {
	if (!ok) throw std::runtime_error("handoff rejected");
}

bool reply(int socket, const std::string &text, const std::vector<int> &fds = {}) {
	iovec io{const_cast<char *>(text.data()), text.size()};
	msghdr msg{};
	msg.msg_iov = &io;
	msg.msg_iovlen = 1;
	alignas(cmsghdr) char control[CMSG_SPACE(maxHandles * sizeof(int))]{};
	if (!fds.empty()) {
		msg.msg_control = control;
		msg.msg_controllen = CMSG_SPACE(fds.size() * sizeof(int));
		auto *c = CMSG_FIRSTHDR(&msg);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(fds.size() * sizeof(int));
		std::memcpy(CMSG_DATA(c), fds.data(), fds.size() * sizeof(int));
	}
	return sendmsg(socket, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(text.size());
}

std::string command(int socket, std::vector<int> &fds) {
	char bytes[64];
	iovec io{bytes, sizeof(bytes)};
	alignas(cmsghdr) char control[CMSG_SPACE(maxHandles * sizeof(int))]{};
	msghdr msg{};
	msg.msg_iov = &io;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof(control);
	auto n = recvmsg(socket, &msg, MSG_CMSG_CLOEXEC);
	check(n > 0 && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)));
	for (auto *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
		check(c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS);
		auto *p = reinterpret_cast<int *>(CMSG_DATA(c));
		fds.insert(fds.end(), p, p + (c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
	}
	return {bytes, size_t(n)};
}
}

// Same-host native values only. No object graphs, socket objects, callbacks,
// passwords or registry files on disk. Rebuild references with live wire IDs.
struct Server::Archive {
	bool loading;
	std::vector<int> fds;
	std::vector<char> data;
	size_t pos = 0;
	void bytes(void *p, size_t n) {
		if (!n) return;
		if (loading) {
			check(n <= data.size() - pos);
			std::memcpy(p, data.data() + pos, n);
			pos += n;
		} else {
			check(n <= maxBytes - data.size());
			data.insert(data.end(), static_cast<char *>(p), static_cast<char *>(p) + n);
		}
	}
	template<class T> void field(T &x) {
		static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>);
		bytes(&x, sizeof x);
	}
	template<class T> void field(std::atomic<T> &x) {
		auto value = x.load();
		field(value);
		if (loading) x.store(value);
	}
	void field(std::string &s) {
		size_t n = s.size();
		field(n);
		check(n <= maxBytes);
		if (loading) s.resize(n);
		bytes(s.data(), n);
	}
	template<class T> void field(std::vector<T> &v) {
		size_t n = v.size();
		field(n);
		check(n <= 100000);
		if (loading) v.resize(n);
		for (auto &x : v) field(x);
	}
	void field(std::unordered_set<std::string> &s) {
		std::vector<std::string> values(s.begin(), s.end());
		field(values);
		if (loading) s.insert(values.begin(), values.end());
	}
	template<class... T> void operator()(T &...values) { (field(values), ...); }
};

void Server::_transfer(Archive &a) {
	_state->requireOwner();
	a(_infos.currentPlayers, _autoKickEnabled, _autoKickTimeout, _lastAutoKickCheck,
	  _spectatorInstance, _nextMatchGeneration, _fireworksState, _banList, _bannedWords,
	  _notice.modified, _notice.text, _infoContent, _fanoutBudget,
	  _nextNetworkGradePublish, _nextNetworkGradeRefresh);
	size_t count = _connections.size();
	a(count);
	check(count < maxHandles && (!a.loading || count + 1 == a.fds.size()));
	std::map<uint32_t, Connection *> ids;
	unsigned players = 0;
	for (size_t i = 0; i < count; ++i) {
		if (a.loading) {
			auto transport = std::make_unique<ServerTcpSocket>();
			transport->adopt(a.fds.at(i + 1));
			std::unique_ptr<sf::TcpSocket> socket = std::move(transport);
			_connections.push_back(std::make_shared<Connection>(socket, _password));
		}
		auto &c = *_connections[i];
		if (!a.loading) {
			check(c._connected && !c._closing && !c._pendingInbound && c._outbound.empty());
			a.fds.push_back(dynamic_cast<ServerTcpSocket &>(*c._socket).nativeHandle());
		}
		a(c._id, c._init, c._shortMessages, c._session, c._ingressSession, c._ingressInLobby,
		  c._soku2Infos, c._versionString, c._uniqueId, c._name, c._realName,
		  c._settings, c._player, c._dir, c._pos.x, c._pos.y, c._posChanged, c._battleStatus,
		  c._machineId,
		  c._room.ip, c._room.port, c._room.ipv6, c._room.port6,
		  c._bufferedBytes, c._bufferedWork, c._graceLogged, c._ingressPausedAt,
		  c._receivePauseCreditMs, c._lastReceiveMs, c._lastChatGapNotice,
		  c._receivedBytes, c._sentBytes, c._receivedPackets, c._controlBudgets,
		  c._fanoutSource, c._messageAdmission, c._blockedNames, c._blockedIps, c._blocklistReady);
		check(c._bufferedBytes <= c._receiveBuffer.size());
		a.bytes(c._receiveBuffer.data(), c._bufferedBytes);
		a(c._lastActivity, c._clientIdle, c._lastPlayingReport, c._directMatch,
		  c._lastAutoKickStateChange, c._battleSeatAutoKickExempt, c._activeMatchAutoKickExempt,
		  c._detachedMatchAutoKickExempt, c._detachedMatchAutoKickExpiresAt,
		  c._autoKickMatchGeneration, c._reportedBattleStatus, c._lastActivityReason,
		  c._lastAutoKickStateReason, c._nonPlayingSince);
		a(c.fireworksCapable, c.noticeBoardCapable, c.networkCapable, c.networkGradeDirty,
		  c.opponentChatCapable, c.networkProbeSent, c.networkNextProbe, c.networkNonce,
		  c.networkQuality, c.networkUdpToken, c.networkUdpPort, c.networkProbeUdp,
		  c.networkUdpMisses, c.networkUdpRetry, c.networkDisplayGrade, c.spectatorEndpointCapable);
		check(c._id && ids.emplace(c._id, &c).second);
		if (c._init) ++players;
		if (a.loading) _prepareConnectionHandlers(c, c._id);
		bool recent = _recentOpponents.count(c.token()) != 0;
		a(recent);
		if (recent) {
			auto &r = _recentOpponents[c.token()];
			a(r.name, r.ip, r.expiresAt);
		}
	}
	check(players == _infos.currentPlayers);
	auto member = [&](Participant &p) {
		auto client = p.lock();
		uint32_t id = client ? client->getId() : 0;
		check(!p.generation || id);
		a(id);
		if (a.loading && id) p = Participant(ids.at(id));
	};
	size_t machines = _machines.size();
	a(machines);
	check(machines <= 256);
	auto it = _machines.begin();
	for (size_t i = 0; i < machines; ++i) {
		uint8_t id = a.loading ? 0 : (it++)->first;
		a(id);
		auto &m = _machines[id];
		a(m.gameInProgress, m.matchGeneration);
		for (auto &p : m.players) member(p);
		member(m.host);
		size_t n = m.spectators.size();
		a(n);
		check(n <= count);
		if (a.loading) m.spectators.resize(n);
		for (auto &p : m.spectators) member(p);
		for (auto &r : m.spectatorEndpoints) a(r.present, r.allowed, r.ipv4, r.ipv6, r.port, r.port6);
	}
	if (a.loading) check(a.pos == a.data.size());
}

bool Server::_managedStartup() try {
	_control = std::stoi(std::getenv("SOKU_HANDOFF_FD"));
	_listener.adopt(std::stoi(std::getenv("SOKU_LISTEN_FD")));
	_networkUdp.adopt(std::stoi(std::getenv("SOKU_UDP_FD")));
	check(_listener.getLocalPort() == _port && _networkUdp.getLocalPort() == _port);
	_networkUdpBound = true;
	auto gate = _network->pause();
	check(reply(_control, "READY " + std::to_string(schema) + " " + std::to_string(PROTOCOL_VERSION)));
	Archive a{true};
	auto action = command(_control, a.fds);
	if (action == "RESTORE") {
		int fd = a.fds.at(0);
		struct stat st{};
		check(fstat(fd, &st) == 0 && st.st_size > 0 && size_t(st.st_size) <= maxBytes);
		a.data.resize(st.st_size);
		check(pread(fd, a.data.data(), a.data.size(), 0) == st.st_size);
		::close(fd);
		_state->invoke([&] {
			_transfer(a);
			for (auto &c : _connections) c->startThread();
		});
		check(reply(_control, "LOADED"));
		action = command(_control, a.fds);
	}
	check(action == "GO" && reply(_control, "ACTIVE"));
	return std::getenv("SOKU_LOCAL_TEST") != nullptr;
} catch (...) { _exit(71); }

bool Server::_protectedSession() const {
	for (auto &c : _connections)
		if (c->_machineId || c->_battleStatus != Lobbies::BATTLE_STATUS_IDLE ||
		    c->_activeMatchAutoKickExempt || c->_detachedMatchAutoKickExempt || c->_directMatch)
			return true;
	for (auto &item : _machines) if (item.second.gameInProgress) return true;
	return false;
}

void Server::_pollControl() {
	char buf[64];
	auto n = recv(_control, buf, sizeof buf, MSG_DONTWAIT);
	if (n < 0) return;
	if (!n) { _control = -1; return; }
	std::string cmd(buf, n);
	if (cmd == "STATUS") {
		_state->invoke([&] {
			unsigned games = 0, watching = 0, exempt = 0;
			for (auto &item : _machines) {
				games += item.second.gameInProgress;
				watching += item.second.spectators.size();
			}
			for (auto &c : _connections) exempt += c->_activeMatchAutoKickExempt;
			reply(_control, "games=" + std::to_string(games) +
				" spectators=" + std::to_string(watching) +
				" exempt=" + std::to_string(exempt) +
				" players=" + std::to_string(_infos.currentPlayers) +
				" connections=" + std::to_string(_connections.size()) +
				" protected=" + std::to_string(_protectedSession()));
		});
		return;
	}
	if (cmd == "RELOAD") { _refreshAnnouncement(); reply(_control, "RELOADED"); return; }
	if (cmd != "FREEZE" && cmd != "SAFE") { reply(_control, "UNKNOWN"); return; }
	auto gate = _network->pause();
	Archive a{false};
	int fd = memfd_create("lobby-state", MFD_CLOEXEC);
	bool sent = false;
	try {
		check(fd >= 0);
		a.fds.push_back(fd);
		_state->invoke([&] {
			check(cmd != "SAFE" || !_protectedSession());
			_transfer(a);
		});
		check(write(fd, a.data.data(), a.data.size()) == ssize_t(a.data.size()));
		sent = reply(_control, "SNAP", a.fds);
	} catch (...) {}
	if (fd >= 0) ::close(fd);
	if (!sent) { reply(_control, "BUSY"); return; }
	// The supervisor alone decides ownership. Never resume on a timeout:
	// the new worker may already have consumed data on these same sockets.
	do { n = recv(_control, buf, sizeof buf, 0); } while (n < 0 && errno == EINTR);
	if (n != 6 || std::memcmp(buf, "RESUME", 6)) _exit(0);
	reply(_control, "RESUMED");
}
#endif
