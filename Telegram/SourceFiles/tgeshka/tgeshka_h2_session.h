/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).

One session of the gateway's HTTP transport (docs/tg-protocol-h2.md in
SteepMans/api-gateway): the byte stream of one MTProto connection over a long
GET down and short GETs up, through a CDN that has neither WebSocket nor
request bodies. The same logic as TGeshkaH2Session of the iOS and Android
clients.

The session knows nothing of the network or timers: the HTTP layer and the
clock come from outside (tgeshka_h2_qt.h in the application, a simulated
gateway in tests/tgeshka_h2_tests.cpp). Every method and every callback runs
on one thread. The owner never destroys the session from its callbacks, and
the HTTP layer and the scheduler outlive it.
*/
#pragma once

#include "tgeshka/tgeshka_h2_wire.h"

#include <functional>
#include <memory>

namespace Tgeshka::H2 {

class Cancellable {
public:
	virtual ~Cancellable() = default;
	virtual void cancel() = 0;

};
using CancellablePtr = std::shared_ptr<Cancellable>;

class Scheduler {
public:
	virtual ~Scheduler() = default;

	// Monotonic time in seconds.
	[[nodiscard]] virtual double now() = 0;
	// The callback runs even if the result is dropped, until cancelled.
	virtual CancellablePtr schedule(
		double delay,
		std::function<void()> callback) = 0;

};

struct Request {
	std::string path;
	std::vector<Field> query;
	std::vector<Field> headers;
	double timeout = 0.;
};

struct Response {
	int status = 0;
	bool duplicate = false;
	std::string body;
};

// Events of one down stream. `ended` has an empty error on a clean end of
// the response; status 0 means no HTTP answer.
struct DownEvents {
	std::function<void(
		int status,
		const std::uint8_t *data,
		std::size_t size)> data;
	std::function<void(int status, const std::string &error)> ended;
};

// The answer of an up request, or the text of a network error.
using UpDone = std::function<void(
	std::optional<Response> response,
	std::string error)>;

// Callbacks never come from inside a call of these methods.
class Http {
public:
	virtual ~Http() = default;

	virtual CancellablePtr openDown(
		const Request &request,
		DownEvents events) = 0;
	virtual void sendUp(const Request &request, UpDone done) = 0;
	// The connection of the ups looks dead: next requests go on a new one.
	virtual void resetUp() = 0;
	// Drops everything; requests already sent may still finish (fin=1).
	virtual void invalidate() = 0;

};

class Session final {
public:
	struct Config {
		std::string token;
		std::string client;
		std::string hint; // The DC address hint `a` of the open request.
		double openTimeout = 15.; // Open request to HELLO, 503 included.
		double resumeHelloTimeout = 20.;
		double resumeWindow = 60.; // Reopens of a broken stream go on.
		double upTimeout = 30.;
		double upRetryWindow = 45.; // Repeats of one up piece go on.
		int maxUpsInFlight = 4;
		double ackInterval = 5.;
		std::optional<double> rotateOverride; // Tests: instead of `rotate`.
		std::optional<int> pingMs; // Tests: PING frames this often.
	};

	struct Failure {
		enum class Kind {
			End, // END frame: the gateway closed the session (v1 codes).
			Refused, // An error answer: HTTP status, `error` and `code`.
			Network,
			Protocol,
		};
		Kind kind = Kind::Network;
		int status = 0;
		std::optional<int> code;
		std::string text;

		[[nodiscard]] std::string describe() const;

		friend inline bool operator==(
			const Failure &,
			const Failure &) = default;
	};

	struct Counters {
		int opens = 0;
		int rotations = 0;
		int resumes = 0;
		int byes = 0;
		int ignoredReopens = 0;
		int downRetries = 0;
		int upRetries = 0;
		int upDuplicates = 0;
		int acks = 0;
		int gaps = 0;
		int ups = 0;
		std::int64_t overlapBytes = 0;
		std::int64_t bytesUp = 0;
		std::int64_t bytesDown = 0;
	};

	Session(Config config, Http &http, Scheduler &scheduler);
	~Session();

	std::function<void(double seconds)> onOpen;
	std::function<void(const std::uint8_t *data, std::size_t size)> onData;
	std::function<void(const Failure &failure)> onFailure;
	std::function<void(const std::string &text)> onLog;

	// Bytes of the up stream in order. The first bytes (the 64-byte init
	// and the first packet) open the session.
	void write(const std::uint8_t *data, std::size_t size);
	// Ends the session; `fin` tells the gateway at once (otherwise it
	// closes the session after `idle` seconds).
	void close(bool fin = true);
	// Tests: breaks the current down stream as a lost connection would.
	void dropCurrentStream();

	[[nodiscard]] std::int64_t received() const {
		return _receiver.received();
	}
	[[nodiscard]] const Counters &counters() const {
		return _counters;
	}
	[[nodiscard]] const std::string &sid() const {
		return _sid;
	}
	[[nodiscard]] bool closed() const {
		return _closed;
	}

private:
	struct Stream;

	template <typename Callback>
	[[nodiscard]] auto guard(Callback callback);

	void openIfReady();
	void fail(Failure failure);
	void teardown();
	void log(const std::string &text);

	[[nodiscard]] Request request(
		const char *path,
		std::vector<Field> query,
		std::vector<Field> extra,
		double timeout);

	void startStream(bool resume);
	void finish(const std::shared_ptr<Stream> &stream);
	void downData(
		int id,
		int status,
		const std::uint8_t *data,
		std::size_t size);
	void downEnded(int id, int status, const std::string &error);
	void handle(Frame &frame, const std::shared_ptr<Stream> &stream);
	void handleHello(
		const Hello &hello,
		const std::shared_ptr<Stream> &stream);
	void armWatchdog(const std::shared_ptr<Stream> &stream);
	void scheduleWatchdog(
		const std::shared_ptr<Stream> &stream,
		double delay);
	void requestReopen(int id, bool rotation);
	void attemptFailed(
		const std::shared_ptr<Stream> &stream,
		int status,
		const std::string &body,
		const std::string &error);

	[[nodiscard]] std::int64_t ackValue() const;
	[[nodiscard]] std::int64_t window() const;
	void scheduleAckTimer();
	void sendAck();

	void pumpUps();
	void sendUp(
		std::uint64_t seq,
		std::shared_ptr<const Bytes> data,
		double deadline,
		double delay,
		bool first);

	const Config _config;
	Http &_http;
	Scheduler &_scheduler;
	std::shared_ptr<bool> _alive;

	Counters _counters;
	std::string _sid;
	std::optional<Hello> _hello;
	bool _closed = false;

	Bytes _initial;
	bool _openScheduled = false;
	bool _openStarted = false;
	Bytes _openFirst;
	double _openStart = 0.;

	Receiver _receiver;
	Acks _acks;
	UpQueue _up;
	DownState _down;
	std::map<int, std::shared_ptr<Stream>> _streams;
	bool _reopenIsRotation = false;
	std::optional<double> _resumeDeadline;
	double _resumeDelay = 0.;
	CancellablePtr _retryTimer;
	CancellablePtr _rotateTimer;
	CancellablePtr _ackTimer;
	int _upEpoch = 0;
	std::uint64_t _requestCounter = 0;

};

} // namespace Tgeshka::H2
