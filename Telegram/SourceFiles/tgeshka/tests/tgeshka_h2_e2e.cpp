/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).

e2e of the HTTP transport against the real gateway (through the CDN or
directly), with the application's own Session and Qt layer: one session
holds for a while, sends req_pq_multi to a DC every few seconds and checks
that every resPQ comes back with its nonce, through rotations (and dropped
streams with -drop). The C++ counterpart of `api-gateway tgcheck -transport
h2 -hold` and of Tests/TGeshkaH2/e2e in the iOS client. Qt Core and Network
only, see .github/workflows/h2-transport.yml:

  h2e2e -url https://<cdn> -token-file <file> [-client desktop/x] [-dc 2]
        [-hold 300] [-every 2] [-drop 0] [-burst 0] [-rotate 0]

The address may come from TGESHKA_CDN_URL and the key from
TGESHKA_TEST_TOKEN instead. Neither is ever printed.
*/
#include "tgeshka/tgeshka_h2_qt.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QTimer>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <random>

namespace {

using namespace Tgeshka::H2;

class Aes256 final {
public:
	explicit Aes256(const std::array<std::uint8_t, 32> &key) {
		const auto &sbox = Sbox();
		_keys.assign(begin(key), end(key));
		auto rcon = std::uint8_t(1);
		for (auto i = 8; i != 60; ++i) {
			auto temp = std::array<std::uint8_t, 4>{
				_keys[(i - 1) * 4],
				_keys[(i - 1) * 4 + 1],
				_keys[(i - 1) * 4 + 2],
				_keys[(i - 1) * 4 + 3],
			};
			if (i % 8 == 0) {
				temp = {
					std::uint8_t(sbox[temp[1]] ^ rcon),
					sbox[temp[2]],
					sbox[temp[3]],
					sbox[temp[0]],
				};
				rcon = XTime(rcon);
			} else if (i % 8 == 4) {
				for (auto &byte : temp) {
					byte = sbox[byte];
				}
			}
			for (auto j = 0; j != 4; ++j) {
				_keys.push_back(_keys[(i - 8) * 4 + j] ^ temp[j]);
			}
		}
	}

	[[nodiscard]] std::array<std::uint8_t, 16> encrypt(
			std::array<std::uint8_t, 16> s) const {
		const auto &sbox = Sbox();
		for (auto i = 0; i != 16; ++i) {
			s[i] ^= _keys[i];
		}
		for (auto round = 1; round <= 14; ++round) {
			for (auto &byte : s) {
				byte = sbox[byte];
			}
			// ShiftRows; the state is column-major: s[row + 4 * column].
			auto t = s;
			for (auto row = 1; row != 4; ++row) {
				for (auto column = 0; column != 4; ++column) {
					t[row + 4 * column] = s[row + 4 * ((column + row) % 4)];
				}
			}
			s = t;
			if (round != 14) {
				for (auto column = 0; column != 4; ++column) {
					const auto a0 = s[4 * column];
					const auto a1 = s[4 * column + 1];
					const auto a2 = s[4 * column + 2];
					const auto a3 = s[4 * column + 3];
					const auto all = std::uint8_t(a0 ^ a1 ^ a2 ^ a3);
					s[4 * column] = a0 ^ all ^ XTime(a0 ^ a1);
					s[4 * column + 1] = a1 ^ all ^ XTime(a1 ^ a2);
					s[4 * column + 2] = a2 ^ all ^ XTime(a2 ^ a3);
					s[4 * column + 3] = a3 ^ all ^ XTime(a3 ^ a0);
				}
			}
			for (auto i = 0; i != 16; ++i) {
				s[i] ^= _keys[round * 16 + i];
			}
		}
		return s;
	}

	[[nodiscard]] static const std::array<std::uint8_t, 256> &Sbox() {
		static const auto result = [] {
			const auto rotl = [](std::uint8_t x, int shift) {
				return std::uint8_t((x << shift) | (x >> (8 - shift)));
			};
			auto sbox = std::array<std::uint8_t, 256>();
			auto p = std::uint8_t(1);
			auto q = std::uint8_t(1);
			do {
				p = p ^ std::uint8_t(p << 1) ^ ((p & 0x80) ? 0x1B : 0);
				q ^= std::uint8_t(q << 1);
				q ^= std::uint8_t(q << 2);
				q ^= std::uint8_t(q << 4);
				if (q & 0x80) {
					q ^= 0x09;
				}
				const auto x = std::uint8_t(
					q ^ rotl(q, 1) ^ rotl(q, 2) ^ rotl(q, 3) ^ rotl(q, 4));
				sbox[p] = x ^ 0x63;
			} while (p != 1);
			sbox[0] = 0x63;
			return sbox;
		}();
		return result;
	}

private:
	[[nodiscard]] static std::uint8_t XTime(std::uint8_t x) {
		return std::uint8_t((x << 1) ^ ((x & 0x80) ? 0x1B : 0));
	}

	std::vector<std::uint8_t> _keys;

};

// AES-256-CTR with a 128-bit big endian counter, as in obfuscated2.
class AesCtr final {
public:
	AesCtr(
		const std::array<std::uint8_t, 32> &key,
		const std::array<std::uint8_t, 16> &iv)
	: _aes(key)
	, _counter(iv) {
	}

	void process(std::uint8_t *data, std::size_t size) {
		for (auto i = std::size_t(); i != size; ++i) {
			if (_used == 16) {
				_stream = _aes.encrypt(_counter);
				_used = 0;
				for (auto k = 15; k >= 0; --k) {
					if (++_counter[k]) {
						break;
					}
				}
			}
			data[i] ^= _stream[_used++];
		}
	}

private:
	Aes256 _aes;
	std::array<std::uint8_t, 16> _counter = {};
	std::array<std::uint8_t, 16> _stream = {};
	int _used = 16;

};

[[nodiscard]] bool AesSelfTest() {
	auto key = std::array<std::uint8_t, 32>();
	for (auto i = 0; i != 32; ++i) {
		key[i] = std::uint8_t(i);
	}
	const auto plain = std::array<std::uint8_t, 16>{
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
	};
	const auto expected = std::array<std::uint8_t, 16>{
		0x8E, 0xA2, 0xB7, 0xCA, 0x51, 0x67, 0x45, 0xBF,
		0xEA, 0xFC, 0x49, 0x90, 0x4B, 0x49, 0x60, 0x89,
	};
	return (Aes256(key).encrypt(plain) == expected)
		&& (Aes256::Sbox()[0x53] == 0xED);
}

[[nodiscard]] std::mt19937_64 &Random() {
	static auto result = std::mt19937_64(std::random_device()());
	return result;
}

// The bytes TcpConnection would write for req_pq_multi: obfuscated2 init,
// abridged packets, no secret.
class MtprotoStream final {
public:
	explicit MtprotoStream(int dc) {
		auto nonce = std::array<std::uint8_t, 64>();
		while (true) {
			for (auto &byte : nonce) {
				byte = std::uint8_t(Random()());
			}
			const auto first = Le32(nonce.data());
			const auto second = Le32(nonce.data() + 4);
			if (nonce[0] != 0xEF
				&& first != 0x44414548U
				&& first != 0x54534F50U
				&& first != 0x20544547U
				&& first != 0xEEEEEEEEU
				&& first != 0xDDDDDDDDU
				&& first != 0x02010316U
				&& second != 0) {
				break;
			}
		}
		nonce[56] = nonce[57] = nonce[58] = nonce[59] = 0xEF;
		nonce[60] = std::uint8_t(dc & 0xFF);
		nonce[61] = std::uint8_t((dc >> 8) & 0xFF);
		auto key = std::array<std::uint8_t, 32>();
		auto iv = std::array<std::uint8_t, 16>();
		std::copy(begin(nonce) + 8, begin(nonce) + 40, begin(key));
		std::copy(begin(nonce) + 40, begin(nonce) + 56, begin(iv));
		_encrypt.emplace(key, iv);
		auto reversed = std::array<std::uint8_t, 48>();
		std::reverse_copy(begin(nonce) + 8, begin(nonce) + 56, begin(reversed));
		std::copy(begin(reversed), begin(reversed) + 32, begin(key));
		std::copy(begin(reversed) + 32, end(reversed), begin(iv));
		_decrypt.emplace(key, iv);
		auto encrypted = nonce;
		_encrypt->process(encrypted.data(), encrypted.size());
		_init.assign(begin(nonce), begin(nonce) + 56);
		_init.insert(end(_init), begin(encrypted) + 56, end(encrypted));
	}

	struct ReqPq {
		Bytes bytes;
		Bytes nonce;
	};
	[[nodiscard]] ReqPq reqPq() {
		auto nonce = Bytes(16);
		for (auto &byte : nonce) {
			byte = std::uint8_t(Random()());
		}
		auto message = Bytes(40);
		const auto now = std::chrono::system_clock::now().time_since_epoch();
		const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
			now).count();
		const auto msgId = (std::uint64_t(ns / 1000000000) << 32)
			| (std::uint64_t(ns % 1000000000) & ~std::uint64_t(3));
		for (auto i = 0; i != 8; ++i) {
			message[8 + i] = std::uint8_t((msgId >> (8 * i)) & 0xFF);
		}
		message[16] = 20;
		const auto constructor = std::uint32_t(0xBE7E8EF1U);
		for (auto i = 0; i != 4; ++i) {
			message[20 + i] = std::uint8_t((constructor >> (8 * i)) & 0xFF);
		}
		std::copy(begin(nonce), end(nonce), begin(message) + 24);
		return { .bytes = packet(message), .nonce = nonce };
	}

	// Decrypts incoming bytes and returns the complete packets.
	[[nodiscard]] std::vector<Bytes> receive(
			const std::uint8_t *data,
			std::size_t size) {
		const auto from = _plain.size();
		_plain.insert(end(_plain), data, data + size);
		_decrypt->process(_plain.data() + from, size);
		auto result = std::vector<Bytes>();
		while (!_plain.empty()) {
			auto n = std::size_t(_plain[0]);
			auto header = std::size_t(1);
			if (n == 0x7F) {
				if (_plain.size() < 4) {
					break;
				}
				n = std::size_t(_plain[1])
					| (std::size_t(_plain[2]) << 8)
					| (std::size_t(_plain[3]) << 16);
				header = 4;
			}
			if (_plain.size() < header + n * 4) {
				break;
			}
			result.emplace_back(
				begin(_plain) + header,
				begin(_plain) + header + n * 4);
			_plain.erase(begin(_plain), begin(_plain) + header + n * 4);
		}
		return result;
	}

	// The nonce of a resPQ, nullopt for anything else.
	[[nodiscard]] static std::optional<Bytes> ResPqNonce(const Bytes &packet) {
		if (packet.size() < 40
			|| std::any_of(begin(packet), begin(packet) + 8, [](auto b) {
				return b != 0;
			})
			|| Le32(packet.data() + 20) != 0x05162463U) {
			return std::nullopt;
		}
		return Bytes(begin(packet) + 24, begin(packet) + 40);
	}

private:
	[[nodiscard]] static std::uint32_t Le32(const std::uint8_t *data) {
		return std::uint32_t(data[0])
			| (std::uint32_t(data[1]) << 8)
			| (std::uint32_t(data[2]) << 16)
			| (std::uint32_t(data[3]) << 24);
	}

	[[nodiscard]] Bytes packet(const Bytes &payload) {
		const auto n = payload.size() / 4;
		auto result = (n < 0x7F)
			? Bytes{ std::uint8_t(n) }
			: Bytes{
				0x7F,
				std::uint8_t(n & 0xFF),
				std::uint8_t((n >> 8) & 0xFF),
				std::uint8_t((n >> 16) & 0xFF),
			};
		result.insert(end(result), begin(payload), end(payload));
		_encrypt->process(result.data(), result.size());
		if (!_init.empty()) {
			result.insert(begin(result), begin(_init), end(_init));
			_init.clear();
		}
		return result;
	}

	std::optional<AesCtr> _encrypt;
	std::optional<AesCtr> _decrypt;
	Bytes _init;
	Bytes _plain;

};

struct Options {
	QString url;
	std::string token;
	std::string client = "desktop/0.0.0-e2e";
	int dc = 2;
	double hold = 300.;
	double every = 2.;
	double drop = 0.;
	int burst = 0;
	double rotate = 0.;
};

[[nodiscard]] std::optional<Options> ParseOptions(const QStringList &list) {
	auto values = std::map<QString, QString>();
	for (auto i = 1; i + 1 < list.size(); i += 2) {
		if (!list[i].startsWith('-')) {
			return std::nullopt;
		}
		values[list[i].mid(1)] = list[i + 1];
	}
	const auto value = [&](const char *name, const QString &fallback) {
		const auto i = values.find(QString::fromLatin1(name));
		return (i != end(values)) ? i->second : fallback;
	};
	auto result = Options();
	result.url = value("url", qEnvironmentVariable("TGESHKA_CDN_URL")).trimmed();
	if (const auto path = value("token-file", QString()); !path.isEmpty()) {
		auto file = QFile(path);
		if (!file.open(QIODevice::ReadOnly)) {
			return std::nullopt;
		}
		result.token = file.read(4096).trimmed().toStdString();
	} else {
		result.token = qEnvironmentVariable(
			"TGESHKA_TEST_TOKEN").trimmed().toStdString();
	}
	result.client = value("client", QString::fromStdString(result.client))
		.toStdString();
	result.dc = value("dc", QStringLiteral("2")).toInt();
	result.hold = value("hold", QStringLiteral("300")).toDouble();
	result.every = value("every", QStringLiteral("2")).toDouble();
	result.drop = value("drop", QStringLiteral("0")).toDouble();
	result.burst = value("burst", QStringLiteral("0")).toInt();
	result.rotate = value("rotate", QStringLiteral("0")).toDouble();
	if (!result.url.startsWith(QStringLiteral("https://"))
		|| result.token.empty()
		|| !result.dc
		|| result.every <= 0.) {
		return std::nullopt;
	}
	return result;
}

class Run final {
public:
	explicit Run(Options options)
	: _options(std::move(options))
	, _http(_options.url, [=, this](const std::string &text) {
		log(text);
		if (text.find("HTTP/2") != std::string::npos) {
			_notHttp2 = true;
		}
	})
	, _mtproto(_options.dc) {
		_started.start();
	}

	void start() {
		auto config = Session::Config{
			.token = _options.token,
			.client = _options.client,
		};
		if (_options.rotate > 0.) {
			config.rotateOverride = _options.rotate;
		}
		_session = std::make_unique<Session>(config, _http, _scheduler);
		_session->onLog = [=, this](const std::string &text) {
			log(text);
		};
		_session->onOpen = [=, this](double seconds) {
			_openMs = seconds * 1000.;
			log("opened in " + std::to_string(int(*_openMs)) + " ms");
		};
		_session->onData = [=, this](const std::uint8_t *data, std::size_t size) {
			received(data, size);
		};
		_session->onFailure = [=, this](const Session::Failure &failure) {
			_failure = failure.describe();
			finish();
		};
		sendReqPq(std::max(1, _options.burst));
		every(_options.every, [=, this] {
			// The DC is busy with a burst for a while and may drop requests
			// behind it: the single ones start when the burst is answered.
			if (_options.burst > 1 && !_burstAnswered && elapsed() < 60.) {
				return;
			}
			sendReqPq(1);
		});
		if (_options.drop > 0.) {
			every(_options.drop, [=, this] {
				_session->dropCurrentStream();
			});
		}
		QTimer::singleShot(int(_options.hold * 1000.), [=, this] {
			drain(elapsed() + 20.);
		});
	}

private:
	[[nodiscard]] double elapsed() const {
		return _started.elapsed() / 1000.;
	}

	void log(const std::string &text) const {
		std::printf("[%7.1f] %s\n", elapsed(), text.c_str());
		std::fflush(stdout);
	}

	void every(double seconds, std::function<void()> callback) {
		const auto timer = new QTimer(QCoreApplication::instance());
		QObject::connect(timer, &QTimer::timeout, [=, this] {
			if (_finished || elapsed() >= _options.hold) {
				timer->stop();
				return;
			}
			callback();
		});
		timer->start(int(seconds * 1000.));
	}

	// A DC answers one request of a burst written at once, so a burst is
	// not waited for: a byte lost or repeated in it breaks AES-CTR of the
	// stream, and the single requests after it go unanswered.
	void sendReqPq(int count) {
		auto bytes = Bytes();
		for (auto i = 0; i != count; ++i) {
			auto request = _mtproto.reqPq();
			bytes.insert(end(bytes), begin(request.bytes), end(request.bytes));
			if (count > 1) {
				_burst.push_back(std::move(request.nonce));
			} else {
				_outstanding.push_back({ std::move(request.nonce), elapsed() });
				++_sent;
			}
		}
		if (count > 1) {
			log("burst of " + std::to_string(count) + " req_pq, "
				+ std::to_string(bytes.size()) + " bytes");
		}
		_session->write(bytes.data(), bytes.size());
	}

	void received(const std::uint8_t *data, std::size_t size) {
		for (const auto &packet : _mtproto.receive(data, size)) {
			const auto nonce = MtprotoStream::ResPqNonce(packet);
			if (!nonce) {
				++_unexpected;
				log("unexpected packet of "
					+ std::to_string(packet.size()) + " bytes");
				continue;
			}
			const auto burst = std::find(begin(_burst), end(_burst), *nonce);
			if (burst != end(_burst)) {
				_burst.erase(burst);
				++_burstAnswered;
				continue;
			}
			const auto i = std::find_if(
				begin(_outstanding),
				end(_outstanding),
				[&](const Outstanding &item) { return item.nonce == *nonce; });
			if (i == end(_outstanding)) {
				++_unexpected;
				log("resPQ with an unknown nonce");
				continue;
			} else if (i != begin(_outstanding)) {
				log("resPQ out of order");
			}
			_latencies.push_back((elapsed() - i->sent) * 1000.);
			_outstanding.erase(i);
			++_answered;
		}
	}

	void drain(double deadline) {
		if (_finished) {
			return;
		} else if (_outstanding.empty() || elapsed() > deadline) {
			_session->close();
			// Lets fin=1 go out before the summary and the exit.
			QTimer::singleShot(1000, [=, this] { finish(); });
			return;
		}
		QTimer::singleShot(500, [=, this] { drain(deadline); });
	}

	void finish() {
		if (_finished) {
			return;
		}
		_finished = true;
		const auto &counters = _session->counters();
		auto sorted = _latencies;
		std::sort(begin(sorted), end(sorted));
		const auto median = sorted.empty() ? 0. : sorted[sorted.size() / 2];
		const auto p90 = sorted.empty()
			? 0.
			: sorted[std::min(sorted.size() - 1, sorted.size() * 9 / 10)];
		std::printf("held %.0f s, open %.0f ms\n", elapsed(), _openMs.value_or(-1.));
		std::printf("req_pq sent %d, answered %d, missing %d, unexpected %d, burst answers %d\n", _sent, _answered, int(_outstanding.size()), _unexpected, _burstAnswered);
		std::printf("resPQ latency median %.0f ms, p90 %.0f ms\n", median, p90);
		std::printf("opens %d, rotations %d, resumes %d, byes %d, ignored reopens %d, down retries %d\n", counters.opens, counters.rotations, counters.resumes, counters.byes, counters.ignoredReopens, counters.downRetries);
		std::printf("ups %d, up retries %d, duplicates %d, acks %d, gaps %d, overlap %lld bytes\n", counters.ups, counters.upRetries, counters.upDuplicates, counters.acks, counters.gaps, (long long)counters.overlapBytes);
		std::printf("bytes up %lld, down %lld\n", (long long)counters.bytesUp, (long long)counters.bytesDown);
		if (_failure) {
			std::printf("FAILURE: %s\n", _failure->c_str());
		}
		if (_notHttp2) {
			std::printf("FAILURE: HTTP/2 was not used\n");
		}
		const auto ok = !_failure
			&& !_notHttp2
			&& _outstanding.empty()
			&& !_unexpected
			&& !counters.gaps
			&& (_answered == _sent);
		std::printf(ok ? "RESULT: OK\n" : "RESULT: FAIL\n");
		std::fflush(stdout);
		QCoreApplication::exit(ok ? 0 : 1);
	}

	struct Outstanding {
		Bytes nonce;
		double sent = 0.;
	};

	const Options _options;
	QElapsedTimer _started;
	QtScheduler _scheduler;
	QtHttp _http;
	std::unique_ptr<Session> _session;
	MtprotoStream _mtproto;
	std::deque<Outstanding> _outstanding;
	std::vector<Bytes> _burst;
	std::vector<double> _latencies;
	std::optional<double> _openMs;
	std::optional<std::string> _failure;
	int _sent = 0;
	int _answered = 0;
	int _unexpected = 0;
	int _burstAnswered = 0;
	bool _notHttp2 = false;
	bool _finished = false;

};

} // namespace

int main(int argc, char *argv[]) {
	auto app = QCoreApplication(argc, argv);
	if (!AesSelfTest()) {
		std::printf("FAIL: AES self test\n");
		return 2;
	}
	const auto options = ParseOptions(app.arguments());
	if (!options) {
		std::printf("usage: h2e2e -url https://... -token-file FILE"
			" [-client desktop/x] [-dc 2] [-hold 300] [-every 2]"
			" [-drop 0] [-burst 0] [-rotate 0]\n"
			"(or TGESHKA_CDN_URL and TGESHKA_TEST_TOKEN in the environment)\n");
		return 2;
	}
	auto run = Run(*options);
	QTimer::singleShot(0, [&] { run.start(); });
	return app.exec();
}
