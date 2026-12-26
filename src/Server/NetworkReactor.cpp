#include "NetworkReactor.hpp"
#ifdef __linux__
#include "Connection.hpp"
#include "AsyncLog.hpp"
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <atomic>
#include <climits>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

struct NetworkReactor::Impl {
	using Timers = std::multimap<Clock::time_point, uint64_t>;
	struct Entry {
		std::shared_ptr<Connection> connection;
		int fd;
		std::function<Interest(uint32_t)> step;
		std::function<void()> finished;
		bool registered = false, queued = false, timed = false;
		uint32_t mask = 0, events = 0;
		Timers::iterator timer;
	};
	int epoll = -1, signal = -1;
	std::thread worker;
	std::mutex mutex, gate;
	bool stopping = false;
	std::vector<Entry> additions;
	std::unordered_set<uint64_t> wakeups;
	std::atomic_bool signaled{false};
	std::unordered_map<uint64_t, Entry> entries;
	std::deque<uint64_t> ready;
	Timers timers;
	std::atomic<uint64_t> active{0}, waits{0}, eventCount{0}, steps{0}, signals{0};

	Impl() {
		epoll = epoll_create1(EPOLL_CLOEXEC);
		signal = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		if (epoll < 0 || signal < 0) { closeDescriptors(); throw std::runtime_error("Cannot initialize network reactor"); }
		epoll_event event{}; event.events = EPOLLIN; event.data.u64 = 0;
		if (epoll_ctl(epoll, EPOLL_CTL_ADD, signal, &event) < 0) {
			closeDescriptors(); throw std::runtime_error("Cannot register network wake descriptor");
		}
		try { worker = std::thread([this] { run(); }); }
		catch (...) { closeDescriptors(); throw; }
	}
	~Impl() { closeDescriptors(); }
	void closeDescriptors() {
		if (signal >= 0) { ::close(signal); signal = -1; }
		if (epoll >= 0) { ::close(epoll); epoll = -1; }
	}
	void notify() {
		if (!signaled.exchange(true)) {
			uint64_t value = 1;
			while (::write(signal, &value, sizeof(value)) < 0 && errno == EINTR) {}
			++signals;
		}
	}
	void enqueue(uint64_t token, uint32_t events = 0) {
		auto found = entries.find(token);
		if (found == entries.end()) return; // Stale fd event / closed transport.
		auto &entry = found->second;
		entry.events |= events;
		if (!entry.queued) { entry.queued = true; ready.push_back(token); }
	}
	bool commands() {
		uint64_t value;
		while (::read(signal, &value, sizeof(value)) > 0 || errno == EINTR) {}
		std::vector<Entry> added;
		std::unordered_set<uint64_t> dirty;
		bool stop;
		{
			std::lock_guard<std::mutex> lock(mutex);
			// Reset under the same lock used by producers, preventing a lost wake.
			signaled.store(false);
			added.swap(additions); dirty.swap(wakeups); stop = stopping;
		}
		for (auto &entry : added) {
			const auto token = entry.connection->token();
			entries.emplace(token, std::move(entry)); ++active;
			enqueue(token);
		}
		for (auto token : dirty) enqueue(token);
		if (stop) for (auto &item : entries) {
			item.second.connection->kick("Server closed"); enqueue(item.first);
		}
		return stop;
	}
	void update(uint64_t token, Entry &entry, const Interest &interest) {
		if (entry.timed) { timers.erase(entry.timer); entry.timed = false; }
		if (interest.deadline != Clock::time_point::max()) {
			entry.timer = timers.emplace(interest.deadline, token); entry.timed = true;
		}
		const auto mask = (interest.read ? EPOLLIN | EPOLLRDHUP : 0u) | (interest.write ? EPOLLOUT : 0u);
		if (mask != entry.mask || (!entry.registered && mask)) {
			if (!mask) {
				if (entry.registered) epoll_ctl(epoll, EPOLL_CTL_DEL, entry.fd, nullptr);
				entry.registered = false;
			} else {
				epoll_event event{}; event.events = mask; event.data.u64 = token;
				if (epoll_ctl(epoll, entry.registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, entry.fd, &event) < 0) {
					entry.connection->kick("Socket registration error"); enqueue(token);
				} else entry.registered = true;
			}
			entry.mask = mask;
		}
		if (interest.immediate) enqueue(token);
	}
	void run() {
		bool stop = false;
		while (!stop || !entries.empty()) {
			int timeout = -1;
			if (!ready.empty()) timeout = 0;
			else if (!timers.empty()) {
				const auto remaining = timers.begin()->first - Clock::now();
				const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
				timeout = ms <= 0 ? 0 : static_cast<int>((std::min)(ms + 1, static_cast<int64_t>(INT_MAX)));
			}
			epoll_event events[128];
			++waits;
			const int count = epoll_wait(epoll, events, 128, timeout);
			if (count < 0 && errno != EINTR) {
				logLine(AsyncLog::Priority::Critical) << "[network-reactor] epoll wait failed errno=" << errno;
				stop = commands();
			}
			for (int i = 0; i < count; ++i) {
				++eventCount;
				if (!events[i].data.u64) { stop = commands(); continue; }
				uint32_t flags = 0;
				if (events[i].events & EPOLLIN) flags |= Read;
				if (events[i].events & EPOLLOUT) flags |= Write;
				if (events[i].events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) flags |= Hangup;
				enqueue(events[i].data.u64, flags);
			}
			const auto now = Clock::now();
			while (!timers.empty() && timers.begin()->first <= now) {
				const auto token = timers.begin()->second;
				auto found = entries.find(token);
				if (found != entries.end()) found->second.timed = false;
				timers.erase(timers.begin()); enqueue(token);
			}
			const auto deadline = Clock::now() + std::chrono::milliseconds(4);
			for (unsigned calls = 0; calls < 64 && !ready.empty() && Clock::now() < deadline; ++calls) {
				const auto token = ready.front(); ready.pop_front();
				auto found = entries.find(token);
				if (found == entries.end()) continue;
				auto &entry = found->second;
				entry.queued = false;
				const auto flags = entry.events; entry.events = 0;
				Interest interest;
				++steps;
				std::lock_guard<std::mutex> lock(gate);
				try { interest = entry.step(flags); }
				catch (const std::exception &e) {
					logLine(AsyncLog::Priority::Critical) << "[network-reactor] token=" << token << " error=" << e.what();
					entry.connection->kick("Internal transport error"); interest.immediate = true;
				} catch (...) { entry.connection->kick("Internal transport error"); interest.immediate = true; }
				if (interest.done) {
					if (entry.timed) timers.erase(entry.timer);
					if (entry.registered) epoll_ctl(epoll, EPOLL_CTL_DEL, entry.fd, nullptr);
					entry.finished(); entries.erase(found); --active;
				} else update(token, entry, interest);
			}
		}
	}
};

NetworkReactor::NetworkReactor() : _impl(std::make_unique<Impl>()) {}
std::unique_lock<std::mutex> NetworkReactor::pause() { return std::unique_lock<std::mutex>(_impl->gate); }
NetworkReactor::~NetworkReactor() { stop(); }
bool NetworkReactor::add(const std::shared_ptr<Connection> &c) {
	std::lock_guard<std::mutex> lock(_impl->mutex);
	if (_impl->stopping) return false;
	const auto *socket = dynamic_cast<const ServerTcpSocket *>(c->_socket.get());
	if (!socket) throw std::logic_error("Reactor requires a ServerTcpSocket");
	_impl->additions.push_back({c, static_cast<int>(socket->nativeHandle()),
		[c](uint32_t events) { return c->_reactorStep(events); }, [c] { c->_transportFinished(); }});
	_impl->notify(); return true;
}
void NetworkReactor::wake(uint64_t token) {
	std::lock_guard<std::mutex> lock(_impl->mutex);
	_impl->wakeups.insert(token); _impl->notify();
}
NetworkReactor::Stats NetworkReactor::stats() const {
	return {_impl->active.load(), _impl->waits.load(), _impl->eventCount.load(), _impl->steps.load(), _impl->signals.load()};
}
void NetworkReactor::stop() {
	{
		std::lock_guard<std::mutex> lock(_impl->mutex);
		_impl->stopping = true; _impl->notify();
	}
	if (_impl->worker.joinable()) _impl->worker.join();
}
#endif
