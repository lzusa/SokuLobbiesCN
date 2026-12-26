#ifndef SOKULOBBIES_NETWORK_REACTOR_HPP
#define SOKULOBBIES_NETWORK_REACTOR_HPP

#include <SFML/Network/TcpSocket.hpp>
// SFML keeps getHandle protected. Accepted sockets are this actual derived
// type; never downcast an ordinary TcpSocket just to access its native handle.
class ServerTcpSocket : public sf::TcpSocket {
public:
	void adopt(int fd) { setBlocking(false); create(fd); }
	sf::SocketHandle nativeHandle() const { return getHandle(); }
};

#ifdef __linux__
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>

class Connection;

// One Linux readiness loop per lobby. Only the loop touches registered sockets.
class NetworkReactor {
public:
	using Clock = std::chrono::steady_clock;
	enum Event : uint32_t { Read = 1, Write = 2, Hangup = 4 };
	struct Interest {
		bool read = true, write = false, immediate = false, done = false;
		Clock::time_point deadline = Clock::time_point::max();
	};
	struct Stats { uint64_t active, waits, events, steps, signals; };
	NetworkReactor();
	~NetworkReactor();
	NetworkReactor(const NetworkReactor &) = delete;
	bool add(const std::shared_ptr<Connection> &connection);
	void wake(uint64_t token);
	Stats stats() const;
	void stop();
	std::unique_lock<std::mutex> pause();
private:
	struct Impl;
	std::unique_ptr<Impl> _impl;
};
#endif
#endif
