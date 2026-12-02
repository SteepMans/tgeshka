/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).

The HTTP layer and the clock of a Tgeshka::H2::Session on Qt Core and
Qt Network only (the e2e test builds it without the application). HTTPS goes
as HTTP/2 (ALPN h2), as the CDN needs: over HTTP/1.1 the edge holds the down
stream in 16 KB pieces. The down stream is read as it comes (readyRead).
Every down stream gets a network manager, and so a connection, of its own:
a dead connection goes away with its stream and is never taken for the next
one. The ups of a session share one manager until a network error.

Both live in the thread that creates them, as the session does.
*/
#pragma once

#include "tgeshka/tgeshka_h2_session.h"

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QUrl>

class QNetworkAccessManager;

namespace Tgeshka::H2 {

class QtScheduler final : public Scheduler {
public:
	QtScheduler();
	~QtScheduler();

	[[nodiscard]] double now() override;
	CancellablePtr schedule(
		double delay,
		std::function<void()> callback) override;

private:
	std::unique_ptr<QObject> _context;

};

class QtHttp final : public Http {
public:
	using Log = std::function<void(const std::string &text)>;

	QtHttp(const QString &baseUrl, Log log);
	~QtHttp();

	CancellablePtr openDown(
		const Request &request,
		DownEvents events) override;
	void sendUp(const Request &request, UpDone done) override;
	void resetUp() override;
	void invalidate() override;

private:
	struct UpManager {
		QPointer<QNetworkAccessManager> network;
		int inFlight = 0;
		bool retired = false;
	};

	void upFinished(const std::shared_ptr<UpManager> &manager);

	const QUrl _base;
	const Log _log;
	const std::shared_ptr<bool> _protocolChecked;
	std::unique_ptr<QObject> _context;
	std::shared_ptr<UpManager> _up;
	std::vector<std::shared_ptr<UpManager>> _retired;
	bool _invalidated = false;

};

} // namespace Tgeshka::H2
