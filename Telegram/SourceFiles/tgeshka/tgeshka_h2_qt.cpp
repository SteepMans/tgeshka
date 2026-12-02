/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).
*/
#include "tgeshka/tgeshka_h2_qt.h"

#include <QtCore/QMetaEnum>
#include <QtCore/QTimer>
#include <QtCore/QUrlQuery>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace Tgeshka::H2 {
namespace {

constexpr auto kResponseBodyLimit = qint64(4096);

// A dropped layer still lets its ups finish for a while: the fin=1 of close.
constexpr auto kUpGraceMs = 3000;

class TimerTask final : public Cancellable {
public:
	explicit TimerTask(QTimer *timer) : _timer(timer) {
	}

	void cancel() override {
		if (const auto timer = _timer.data()) {
			_timer = nullptr;
			timer->stop();
			timer->deleteLater();
		}
	}

private:
	QPointer<QTimer> _timer;

};

struct DownShared {
	DownEvents events;
	bool cancelled = false;
};

class DownTask final : public Cancellable {
public:
	DownTask(
		QNetworkAccessManager *network,
		QNetworkReply *reply,
		QObject *context,
		std::shared_ptr<DownShared> shared)
	: _network(network)
	, _reply(reply)
	, _context(context)
	, _shared(std::move(shared)) {
	}

	~DownTask() {
		cancel();
	}

	void cancel() override {
		if (_shared->cancelled) {
			return;
		}
		_shared->cancelled = true;
		if (_reply && _context) {
			QObject::disconnect(_reply, nullptr, _context, nullptr);
		}
		if (_reply) {
			_reply->abort();
		}
		if (_network) {
			_network->deleteLater();
		}
	}

private:
	QPointer<QNetworkAccessManager> _network;
	QPointer<QNetworkReply> _reply;
	QPointer<QObject> _context;
	std::shared_ptr<DownShared> _shared;

};

[[nodiscard]] QNetworkAccessManager *CreateManager() {
	const auto result = new QNetworkAccessManager();
	result->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
	result->setAutoDeleteReplies(false);
	return result;
}

[[nodiscard]] QNetworkRequest Prepare(
		const QUrl &base,
		const Request &request) {
	auto url = base;
	auto path = url.path();
	while (path.endsWith('/')) {
		path.chop(1);
	}
	url.setPath(path + QString::fromStdString(request.path));
	auto query = QUrlQuery();
	for (const auto &field : request.query) {
		query.addQueryItem(
			QString::fromStdString(field.name),
			QString::fromStdString(field.value));
	}
	url.setQuery(query);
	url.setFragment(QString());

	auto result = QNetworkRequest(url);
	for (const auto &field : request.headers) {
		result.setRawHeader(
			QByteArray::fromStdString(field.name),
			QByteArray::fromStdString(field.value));
	}
	result.setAttribute(QNetworkRequest::Http2AllowedAttribute, true);
	result.setAttribute(
		QNetworkRequest::CacheLoadControlAttribute,
		QNetworkRequest::AlwaysNetwork);
	result.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
	result.setAttribute(
		QNetworkRequest::CookieLoadControlAttribute,
		QNetworkRequest::Manual);
	result.setAttribute(
		QNetworkRequest::CookieSaveControlAttribute,
		QNetworkRequest::Manual);
	result.setAttribute(
		QNetworkRequest::RedirectPolicyAttribute,
		QNetworkRequest::ManualRedirectPolicy);
	if (request.timeout > 0.) {
		result.setTransferTimeout(int(request.timeout * 1000.));
	}
	return result;
}

[[nodiscard]] int HttpStatus(QNetworkReply *reply) {
	return reply->attribute(
		QNetworkRequest::HttpStatusCodeAttribute).toInt();
}

// The name of the error, never its text: Qt texts carry the host name.
[[nodiscard]] std::string ErrorName(QNetworkReply::NetworkError error) {
	const auto key = QMetaEnum::fromType<QNetworkReply::NetworkError>(
	).valueToKey(error);
	return key ? std::string(key) : ("error " + std::to_string(int(error)));
}

// A network failure of a request; empty for an answer of the server.
[[nodiscard]] std::string FailureText(QNetworkReply *reply, int status) {
	const auto error = reply->error();
	const auto code = int(error);
	const auto answer = (code >= 201 && code <= 299)
		|| (code >= 401 && code <= 499);
	return (error == QNetworkReply::NoError || (status > 0 && answer))
		? std::string()
		: ErrorName(error);
}

void CheckProtocol(
		QNetworkReply *reply,
		const QtHttp::Log &log,
		const std::shared_ptr<bool> &checked) {
	if (*checked) {
		return;
	}
	*checked = true;
	const auto http2 = reply->attribute(
		QNetworkRequest::Http2WasUsedAttribute).toBool();
	if (!http2 && log) {
		log("HTTP/2 was not used: the CDN will hold the down stream");
	}
}

[[nodiscard]] const std::uint8_t *Raw(const QByteArray &bytes) {
	return reinterpret_cast<const std::uint8_t*>(bytes.constData());
}

} // namespace

QtScheduler::QtScheduler() : _context(std::make_unique<QObject>()) {
}

QtScheduler::~QtScheduler() = default;

double QtScheduler::now() {
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

CancellablePtr QtScheduler::schedule(
		double delay,
		std::function<void()> callback) {
	const auto timer = new QTimer(_context.get());
	timer->setSingleShot(true);
	QObject::connect(timer, &QTimer::timeout, timer, [=] {
		timer->deleteLater();
		callback();
	});
	const auto ms = std::min(
		std::ceil(std::max(delay, 0.) * 1000.),
		double(std::numeric_limits<int>::max()));
	timer->start(int(ms));
	return std::make_shared<TimerTask>(timer);
}

QtHttp::QtHttp(const QString &baseUrl, Log log)
: _base(baseUrl)
, _log(std::move(log))
, _protocolChecked(std::make_shared<bool>(false))
, _context(std::make_unique<QObject>()) {
}

QtHttp::~QtHttp() {
	_context = nullptr;
	if (_up) {
		_retired.push_back(std::exchange(_up, nullptr));
	}
	for (const auto &manager : _retired) {
		if (const auto network = manager->network.data()) {
			if (manager->inFlight) {
				QTimer::singleShot(kUpGraceMs, network, [=] {
					network->deleteLater();
				});
			} else {
				network->deleteLater();
			}
		}
	}
}

CancellablePtr QtHttp::openDown(const Request &request, DownEvents events) {
	const auto network = CreateManager();
	const auto context = new QObject(network);
	const auto reply = network->get(Prepare(_base, request));
	const auto shared = std::make_shared<DownShared>();
	shared->events = std::move(events);
	const auto log = _log;
	const auto checked = _protocolChecked;
	QObject::connect(reply, &QNetworkReply::readyRead, context, [=] {
		const auto status = HttpStatus(reply);
		if (status > 0) {
			CheckProtocol(reply, log, checked);
		}
		const auto bytes = reply->readAll();
		if (!bytes.isEmpty()) {
			shared->events.data(status, Raw(bytes), bytes.size());
		}
	});
	QObject::connect(reply, &QNetworkReply::finished, context, [=] {
		const auto status = HttpStatus(reply);
		const auto error = FailureText(reply, status);
		const auto bytes = reply->readAll();
		if (!bytes.isEmpty()) {
			shared->events.data(status, Raw(bytes), bytes.size());
		}
		if (!shared->cancelled) {
			shared->events.ended(status, error);
		}
	});
	return std::make_shared<DownTask>(network, reply, context, shared);
}

void QtHttp::sendUp(const Request &request, UpDone done) {
	if (_invalidated) {
		return;
	} else if (!_up || !_up->network) {
		_up = std::make_shared<UpManager>();
		_up->network = CreateManager();
	}
	const auto manager = _up;
	const auto reply = manager->network->get(Prepare(_base, request));
	++manager->inFlight;
	const auto log = _log;
	const auto checked = _protocolChecked;
	QObject::connect(reply, &QNetworkReply::finished, _context.get(), [=, this] {
		const auto status = HttpStatus(reply);
		auto response = std::optional<Response>();
		auto error = std::string();
		if (status > 0) {
			CheckProtocol(reply, log, checked);
			response = Response{
				.status = status,
				.duplicate = (reply->rawHeader(kDupHeader) == "1"),
				.body = reply->read(kResponseBodyLimit).toStdString(),
			};
		} else {
			error = FailureText(reply, status);
			if (error.empty()) {
				error = "no answer";
			}
		}
		reply->deleteLater();
		upFinished(manager);
		done(std::move(response), std::move(error));
	});
}

void QtHttp::upFinished(const std::shared_ptr<UpManager> &manager) {
	--manager->inFlight;
	if (!manager->retired || manager->inFlight > 0) {
		return;
	}
	if (const auto network = manager->network.data()) {
		network->deleteLater();
	}
	_retired.erase(
		std::remove(begin(_retired), end(_retired), manager),
		end(_retired));
}

void QtHttp::resetUp() {
	const auto manager = std::exchange(_up, nullptr);
	if (!manager) {
		return;
	}
	manager->retired = true;
	if (manager->inFlight > 0) {
		_retired.push_back(manager);
	} else if (const auto network = manager->network.data()) {
		network->deleteLater();
	}
}

void QtHttp::invalidate() {
	_invalidated = true;
	resetUp();
}

} // namespace Tgeshka::H2
