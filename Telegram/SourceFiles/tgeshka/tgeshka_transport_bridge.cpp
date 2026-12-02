/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).
*/
#include "tgeshka/tgeshka_transport_bridge.h"

#include "tgeshka/tgeshka_gateway.h"
#include "tgeshka/tgeshka_lang.h"
#include "base/timer.h"
#include "core/application.h"
#include "core/core_gateway.h"
#include "mtproto/mtproto_gateway.h"
#include "window/window_controller.h"
#include "settings.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>

namespace Tgeshka {
namespace {

constexpr auto kCloseRevoked = 4401;
constexpr auto kToastInterval = crl::time(60000);

// While the route is the CDN, the direct entry is tried this often.
constexpr auto kProbeMin = crl::time(5 * 60 * 1000);
constexpr auto kProbeMax = crl::time(60 * 60 * 1000);
constexpr auto kProbeTick = crl::time(60 * 1000);

// A WebSocket that fails this soon after a successful probe means
// the probe does not tell the truth: the next one waits twice as long.
constexpr auto kProbeFlap = crl::time(2 * 60 * 1000);

constexpr auto kRouteFile = "tgeshka_route";

struct Route {
	rpl::variable<bool> cdn = false;
	std::unique_ptr<base::Timer> probeTimer;
	crl::time probeInterval = kProbeMin;
	crl::time lastProbe = 0;
	crl::time lastProbeOk = 0;
	bool probing = false;
};

[[nodiscard]] Route &RouteData() {
	static auto result = Route();
	return result;
}

[[nodiscard]] MTP::GatewaySettings ToTransport(const GatewayConfig &config) {
	// The CDN leads to the gateway of the build only.
	const auto host = QUrl(config.url).host();
	const auto builtIn = !host.isEmpty()
		&& (host == QUrl(DefaultGatewayUrl()).host());
	return {
		.url = config.url,
		.token = config.token,
		.cdnUrl = builtIn ? DefaultCdnUrl() : QString(),
	};
}

[[nodiscard]] QString RoutePath() {
	return cWorkingDir() + u"tdata/"_q + QString::fromLatin1(kRouteFile);
}

[[nodiscard]] bool ReadRouteCdn() {
	auto file = QFile(RoutePath());
	return file.open(QIODevice::ReadOnly)
		&& (file.read(16).trimmed() == "cdn");
}

void WriteRoute(bool cdn) {
	const auto path = RoutePath();
	QDir().mkpath(QFileInfo(path).absolutePath());
	auto file = QFile(path);
	if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		file.write(cdn ? "cdn" : "direct");
	}
}

void SetRoute(bool cdn) {
	auto &route = RouteData();
	if (route.cdn.current() == cdn) {
		return;
	}
	route.cdn = cdn;
	WriteRoute(cdn);
	LOG(("TGeshka: connection route, %1."
		).arg(cdn ? u"CDN"_q : u"direct"_q));
}

void RouteEvent(MTP::GatewayRouteEvent event) {
	using Event = MTP::GatewayRouteEvent;
	auto &route = RouteData();
	const auto now = crl::now();
	switch (event) {
	case Event::DirectOpened:
		route.probeInterval = kProbeMin;
		SetRoute(false);
		break;
	case Event::DirectFailed:
		if (!route.cdn.current()
			&& route.lastProbeOk
			&& (now - route.lastProbeOk < kProbeFlap)) {
			route.probeInterval = std::min(2 * route.probeInterval, kProbeMax);
			LOG(("TGeshka: the direct entry failed right after a probe, "
				"next probe in %1 s.").arg(route.probeInterval / 1000));
		}
		route.lastProbe = now;
		SetRoute(true);
		break;
	case Event::CdnFailed:
		SetRoute(false);
		break;
	case Event::CdnOpened:
		break;
	}
}

// GET /v1/info on the direct entry: when it answers, the connections
// leave the CDN.
void Probe() {
	auto &route = RouteData();
	const auto &config = CurrentGatewayConfig();
	if (route.probing
		|| config.needsToken()
		|| !MTP::GatewayCdnAvailable()
		|| (!route.cdn.current() && !MTP::GatewayCdnConnections())) {
		return;
	}
	const auto now = crl::now();
	if (route.lastProbe && (now - route.lastProbe < route.probeInterval)) {
		return;
	}
	route.probing = true;
	route.lastProbe = now;
	CheckAccessKey(config.url, config.token, [](KeyCheckResult result) {
		auto &route = RouteData();
		route.probing = false;
		if (result.type != KeyCheckResult::Type::Ok) {
			LOG(("TGeshka: the direct entry does not answer yet."));
			return;
		}
		LOG(("TGeshka: the direct entry answers again, leaving the CDN."));
		route.lastProbeOk = crl::now();
		MTP::SetGatewayRouteCdn(false);
		SetRoute(false);
		Core::RestartGatewayConnections();
	});
}

void StartRoute() {
	auto &route = RouteData();
	const auto cdn = MTP::GatewayCdnAvailable() && ReadRouteCdn();
	MTP::SetGatewayRouteCdn(cdn);
	route.cdn = cdn;
	if (cdn) {
		LOG(("TGeshka: connection route from the last launch, CDN."));
	}
	if (!route.probeTimer) {
		route.probeTimer = std::make_unique<base::Timer>(Probe);
		route.probeTimer->callEach(kProbeTick);
	}
}

[[nodiscard]] GatewayStatus StatusFromError(int code) {
	switch (code) {
	case MTP::kGatewayNoToken: return GatewayStatus::Unknown;
	case MTP::kGatewayRejected:
	case kCloseRevoked: return GatewayStatus::Rejected;
	}
	return GatewayStatus::Failed;
}

bool Started = false;

rpl::lifetime &Lifetime() {
	static auto result = rpl::lifetime();
	return result;
}

} // namespace

void StartTransport() {
	Started = true;
	const auto &config = CurrentGatewayConfig();
	const auto developerToken = !qEnvironmentVariable(
		"TGGW_TOKEN_FILE").isEmpty();
	if (config.needsToken() && developerToken) {
		// Keep TGGW_URL / TGGW_TOKEN_FILE from the environment.
		LOG(("TGeshka: no stored gateway key, using the environment."));
	} else {
		MTP::SetGateway(ToTransport(config));
	}
	StartRoute();

	Lifetime().destroy();
	MTP::GatewayOpened(
	) | rpl::on_next([] {
		SetGatewayStatus(GatewayStatus::Connected);
	}, Lifetime());
	MTP::GatewayErrors(
	) | rpl::on_next([](const MTP::GatewayError &error) {
		const auto status = StatusFromError(error.code);
		SetGatewayStatus(status);
		SetGatewayLastError(error.code, error.reason);
		static auto lastToast = crl::time();
		const auto now = crl::now();
		if (status == GatewayStatus::Rejected
			&& (!lastToast || now - lastToast > kToastInterval)) {
			lastToast = now;
			if (const auto window = Core::App().activeWindow()) {
				window->showToast(Tr(
					u"The gateway rejected the access key. Update it: "
					"Settings > TGeshka > Gateway connection."_q,
					u"Шлюз не принял ключ доступа. Обновите его: "
					"Настройки > TGeshka > Подключение через шлюз."_q));
			}
		}
	}, Lifetime());
	MTP::GatewayRouteEvents(
	) | rpl::on_next([](MTP::GatewayRouteEvent event) {
		RouteEvent(event);
	}, Lifetime());
}

void ApplyToTransport(const GatewayConfig &config) {
	if (!Started) {
		return; // StartTransport() will pass the current settings.
	}
	LOG(("TGeshka: gateway settings changed, key: %1"
		).arg(Logs::b(config.hasToken())));
	const auto settings = ToTransport(config);
	if (settings.cdnUrl.isEmpty()) {
		MTP::SetGatewayRouteCdn(false);
		SetRoute(false);
	}
	Core::ApplyGateway(settings);
}

rpl::producer<bool> GatewayRouteCdnValue() {
	return RouteData().cdn.value();
}

void ResetGatewayRoute() {
	auto &route = RouteData();
	route.probeInterval = kProbeMin;
	MTP::SetGatewayRouteCdn(false);
	SetRoute(false);
}

} // namespace Tgeshka
