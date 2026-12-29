#include "audio-map-dock.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <obs.h>

#include <QFont>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

QString formatDb(double amp)
{
	if (amp <= 0.00001)
		return QStringLiteral("-inf dB");
	double db = 20.0 * std::log10(amp);
	return QString::number(db, 'f', 1) + QStringLiteral(" dB");
}

bool isAudioMonitorFilterId(const char *id)
{
	return id && std::strcmp(id, "audio_monitor") == 0;
}

QHash<QString, QString> loadWindowsDeviceNames()
{
	QHash<QString, QString> map;
#ifdef _WIN32
	const wchar_t *basePath = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio";
	struct DirInfo {
		const wchar_t *sub;
		const char *prefix;
	};
	const DirInfo dirs[] = {
		{L"Capture", "{0.0.1.00000000}."},
		{L"Render", "{0.0.0.00000000}."},
	};

	auto readRegStr = [](HKEY key, const wchar_t *valueName) -> QString {
		DWORD type = 0;
		DWORD size = 0;
		if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &size) != ERROR_SUCCESS)
			return {};
		if (type != REG_SZ && type != REG_EXPAND_SZ)
			return {};
		if (size < sizeof(wchar_t))
			return {};
		QByteArray buf(static_cast<int>(size), 0);
		if (RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &size) !=
		    ERROR_SUCCESS)
			return {};
		return QString::fromWCharArray(reinterpret_cast<const wchar_t *>(buf.constData()));
	};

	for (const auto &d : dirs) {
		QString path = QString::fromWCharArray(basePath) + QStringLiteral("\\") + QString::fromWCharArray(d.sub);
		HKEY dirKey = nullptr;
		if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, reinterpret_cast<LPCWSTR>(path.utf16()), 0, KEY_READ, &dirKey) !=
		    ERROR_SUCCESS)
			continue;

		DWORD index = 0;
		wchar_t guidBuf[256];
		while (true) {
			DWORD guidLen = 256;
			LONG rc = RegEnumKeyExW(dirKey, index++, guidBuf, &guidLen, nullptr, nullptr, nullptr, nullptr);
			if (rc != ERROR_SUCCESS)
				break;
			QString guid = QString::fromWCharArray(guidBuf, static_cast<int>(guidLen));
			QString propPath = guid + QStringLiteral("\\Properties");
			HKEY propKey = nullptr;
			if (RegOpenKeyExW(dirKey, reinterpret_cast<LPCWSTR>(propPath.utf16()), 0, KEY_READ, &propKey) !=
			    ERROR_SUCCESS)
				continue;

			QString desc = readRegStr(propKey, L"{a45c254e-df1c-4efd-8020-67d146a850e0},2");
			QString iface = readRegStr(propKey, L"{b3f8fa53-0004-438e-9003-51a46e139bfc},6");
			RegCloseKey(propKey);

			if (!desc.isEmpty()) {
				QString keyId = QString::fromUtf8(d.prefix) + guid.toLower();
				map.insert(keyId, iface.isEmpty() ? desc : (desc + QStringLiteral(" (") + iface + QStringLiteral(")")));
			}
		}
		RegCloseKey(dirKey);
	}
#endif
	return map;
}

struct EnumCtx {
	QVector<AudioSourceEntry> *sources;
	const QHash<QString, QString> *devMap;
};

void enumFilterCallback(obs_source_t *, obs_source_t *filter, void *param)
{
	auto *entry = static_cast<AudioSourceEntry *>(param);
	const char *fid = obs_source_get_id(filter);
	if (!isAudioMonitorFilterId(fid))
		return;

	AudioMonitorEntry am;
	am.name = QString::fromUtf8(obs_source_get_name(filter));
	am.enabled = obs_source_enabled(filter);

	obs_data_t *fset = obs_source_get_settings(filter);
	if (fset) {
		const char *devName = obs_data_get_string(fset, "deviceName");
		const char *devId = obs_data_get_string(fset, "device");
		if (devName && devName[0] != '\0')
			am.device = QString::fromUtf8(devName);
		else if (devId && devId[0] != '\0')
			am.device = QString::fromUtf8(devId);
		else
			am.device = QStringLiteral("默认设备");

		if (obs_data_has_user_value(fset, "volume"))
			am.volPct = obs_data_get_double(fset, "volume");
		else
			am.volPct = 100.0;
		am.volDb = formatDb(am.volPct / 100.0);
		am.linked = obs_data_get_bool(fset, "linked");
		obs_data_release(fset);
	}

	entry->monitors.push_back(am);
}

bool enumSourceCallback(void *param, obs_source_t *src)
{
	if (!src)
		return true;
	const uint32_t flags = obs_source_get_output_flags(src);
	if (!(flags & OBS_SOURCE_AUDIO))
		return true;

	const obs_source_type type = obs_source_get_type(src);
	if (type != OBS_SOURCE_TYPE_INPUT)
		return true;

	auto *ctx = static_cast<EnumCtx *>(param);
	AudioSourceEntry entry;
	entry.name = QString::fromUtf8(obs_source_get_name(src));
	entry.sourceId = QString::fromUtf8(obs_source_get_id(src));
	entry.volAmp = obs_source_get_volume(src);
	entry.volDb = formatDb(entry.volAmp);
	entry.muted = obs_source_muted(src);
	entry.monitoringType = static_cast<int>(obs_source_get_monitoring_type(src));
	entry.isDesktop = entry.sourceId == QStringLiteral("wasapi_output_capture") ||
			  entry.name.contains(QStringLiteral("桌面"));

	const uint32_t mixers = obs_source_get_audio_mixers(src);
	for (int i = 0; i < 6; ++i) {
		if (mixers & (1u << i))
			entry.tracks.push_back(i + 1);
	}

	obs_data_t *settings = obs_source_get_settings(src);
	if (settings) {
		if (entry.sourceId == QStringLiteral("wasapi_process_output_capture")) {
			QString win = QString::fromUtf8(obs_data_get_string(settings, "window"));
			QStringList parts = win.split(':');
			QString exe = parts.isEmpty() ? QStringLiteral("应用音频") : parts.last();
			if (exe.isEmpty())
				exe = QStringLiteral("应用音频");
			entry.inputLabel = QStringLiteral("应用: ") + exe;
			entry.inputKind = QStringLiteral("app");
		} else {
			QString devId = QString::fromUtf8(obs_data_get_string(settings, "device_id"));
			if (devId.isEmpty() || devId == QStringLiteral("default")) {
				entry.inputLabel = QStringLiteral("系统默认设备");
				entry.inputKind = QStringLiteral("default");
			} else {
				QString friendly = ctx->devMap->value(devId.toLower(), devId);
				entry.inputLabel = friendly;
				if (friendly.contains(QStringLiteral("cable"), Qt::CaseInsensitive))
					entry.inputKind = QStringLiteral("virtual");
				else if (friendly.contains(QStringLiteral("ssl"), Qt::CaseInsensitive))
					entry.inputKind = QStringLiteral("hardware");
				else
					entry.inputKind = QStringLiteral("device");
			}
		}
		obs_data_release(settings);
	}

	obs_source_enum_filters(src, enumFilterCallback, &entry);
	ctx->sources->push_back(entry);
	return true;
}

QVector<CheckItem> runChecks(const QVector<AudioSourceEntry> &sources)
{
	QVector<CheckItem> checks;

	bool desktopActive = false;
	bool sendsToSsl2 = false;
	for (const auto &s : sources) {
		if (s.isDesktop && !s.muted)
			desktopActive = true;
		for (const auto &am : s.monitors) {
			if (am.enabled && am.device.contains(QStringLiteral("ssl"), Qt::CaseInsensitive))
				sendsToSsl2 = true;
		}
	}

	if (desktopActive && sendsToSsl2) {
		checks.push_back({2, QStringLiteral("桌面音频未静音（回声风险）"),
				  QStringLiteral("Audio Monitor 正送往 SSL 2，未静音桌面音频会把监听声抓回直播。")});
	}

	for (const auto &s : sources) {
		const bool isMic = s.name.contains(QStringLiteral("麦")) ||
				   s.name.contains(QStringLiteral("mic"), Qt::CaseInsensitive);
		const double db = s.volAmp > 0.00001 ? 20.0 * std::log10(s.volAmp) : -999.0;

		if (s.monitoringType != 0) {
			checks.push_back({1, QStringLiteral("「%1」开启了 OBS 原生监听").arg(s.name),
					  QStringLiteral("建议在高级音频属性中关闭监听，避免延迟与双重人声。")});
		}

		QHash<QString, int> targetCounts;
		for (const auto &am : s.monitors) {
			if (!am.enabled)
				continue;
			const QString key = am.device.toLower();
			targetCounts[key] = targetCounts.value(key, 0) + 1;

			if (am.linked && db > -900.0 && std::fabs(db) > 0.5) {
				checks.push_back({1, QStringLiteral("「%1」监听音量已联动源音量").arg(s.name),
						  QStringLiteral("源推子为 %1，会连带拉动监听输出。").arg(s.volDb)});
			}
			if (isMic && key.contains(QStringLiteral("ssl"))) {
				checks.push_back({2, QStringLiteral("「%1」监听滤镜送往 SSL 2").arg(s.name),
						  QStringLiteral("会与硬件 Monitor Mix 叠音产生延迟重影。")});
			}
		}

		for (auto it = targetCounts.constBegin(); it != targetCounts.constEnd(); ++it) {
			if (it.value() > 1) {
				checks.push_back({2, QStringLiteral("「%1」存在 %2 个重复监听滤镜").arg(s.name).arg(it.value()),
						  QStringLiteral("重复送往同一设备会导致叠音翻倍。")});
			}
		}

		if (isMic && !s.muted && db < -15.0) {
			checks.push_back({1, QStringLiteral("「%1」音量偏低（%2）").arg(s.name, s.volDb),
					  QStringLiteral("观众端人声可能过小，建议保持在 0.0 dB 附近。")});
		}

		if (s.tracks.isEmpty() && !s.muted) {
			checks.push_back({1, QStringLiteral("「%1」未勾选任何音轨").arg(s.name),
					  QStringLiteral("该音频源不会进入推流或录制。")});
		}
	}

	if (checks.isEmpty()) {
		checks.push_back({0, QStringLiteral("全部检查通过"),
				  QStringLiteral("无回声回路、无重复监听、无原生监听冲突、音量正常。")});
	}

	return checks;
}

void drawWire(QPainter &p, const QPointF &a, const QPointF &b, const QColor &color, bool dashed)
{
	QPainterPath path;
	const qreal dx = std::max<qreal>(28.0, (b.x() - a.x()) * 0.5);
	path.moveTo(a);
	path.cubicTo(a.x() + dx, a.y(), b.x() - dx, b.y(), b.x(), b.y());
	QPen pen(color, dashed ? 1.5 : 2.2);
	if (dashed) {
		pen.setStyle(Qt::DashLine);
		QColor c = color;
		c.setAlpha(110);
		pen.setColor(c);
	}
	p.setPen(pen);
	p.setBrush(Qt::NoBrush);
	p.drawPath(path);
}

} // namespace

AudioMapCanvas::AudioMapCanvas(QWidget *parent) : QWidget(parent)
{
	setAttribute(Qt::WA_StyledBackground, false);
	setMinimumWidth(680);
}

void AudioMapCanvas::setData(const QVector<AudioSourceEntry> &sources, const QVector<CheckItem> &checks)
{
	m_sources = sources;
	m_checks = checks;
	setMinimumHeight(computeRequiredHeight());
	update();
}

int AudioMapCanvas::computeRequiredHeight() const
{
	const int checkRows = static_cast<int>(m_checks.size()) * 44 + 12;
	int routeRows = 0;
	for (const auto &s : m_sources) {
		int branches = (s.tracks.isEmpty() ? 0 : 1) + static_cast<int>(s.monitors.size());
		routeRows += std::max(1, branches);
	}
	const int graphHeight = 40 + std::max(1, routeRows) * 58 + 20;
	return std::max(220, checkRows + graphHeight);
}

void AudioMapCanvas::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing, true);
	p.setRenderHint(QPainter::TextAntialiasing, true);

	const int W = width();
	const int pad = 10;

	const QPalette pal = palette();
	const QColor winBg = pal.color(QPalette::Window);
	const bool isDark = winBg.lightness() < 128;

	// Dynamic colors synced directly to active OBS theme palette
	const QColor cBg(0, 0, 0, 0);
	QColor cCard = pal.color(QPalette::Base);
	if (!cCard.isValid() || cCard == winBg)
		cCard = pal.color(QPalette::Button);
	if (cCard == winBg)
		cCard = isDark ? winBg.lighter(130) : winBg.darker(106);
	cCard.setAlpha(235);

	const QColor cText = pal.color(QPalette::WindowText);
	QColor cMuted = pal.color(QPalette::PlaceholderText);
	if (!cMuted.isValid() || cMuted == cText) {
		cMuted = cText;
		cMuted.setAlpha(165);
	}

	const QColor cHighlight = pal.color(QPalette::Highlight).isValid() ? pal.color(QPalette::Highlight)
									   : QColor(131, 56, 236);
	const QColor cBorder = pal.color(QPalette::Mid).isValid() ? pal.color(QPalette::Mid) : cHighlight;
	const QColor cBlue = pal.color(QPalette::Link).isValid() ? pal.color(QPalette::Link) : QColor(58, 134, 255);
	const QColor cViolet = cHighlight;
	const QColor cPink = cHighlight.lighter(isDark ? 120 : 95);
	const QColor cYellow = QColor(255, 190, 11);
	const QColor cMint = QColor(6, 214, 160);
	const QColor cError = QColor(255, 59, 107);

	p.fillRect(rect(), cBg);

	QFont fTitle = font();
	fTitle.setPointSize(9);
	fTitle.setBold(true);

	QFont fBody = font();
	fBody.setPointSize(8);
	fBody.setBold(false);

	// 1. Draw health check cards at top
	int y = pad;
	for (const auto &ck : m_checks) {
		QColor accent = ck.level == 2 ? cError : (ck.level == 1 ? cYellow : cMint);
		QColor fill = accent;
		fill.setAlpha(isDark ? (ck.level == 0 ? 28 : 38) : (ck.level == 0 ? 26 : 34));
		QColor border = accent;
		border.setAlpha(170);

		QRectF card(pad, y, W - pad * 2, 36);
		p.setBrush(fill);
		p.setPen(QPen(border, 1.0));
		p.drawRoundedRect(card, 8, 8);

		p.setFont(fTitle);
		p.setPen(isDark ? accent.lighter(120) : accent.darker(130));
		p.drawText(QRectF(card.left() + 10, card.top() + 3, card.width() - 20, 16), Qt::AlignLeft | Qt::AlignVCenter,
			   ck.title);

		p.setFont(fBody);
		p.setPen(cMuted);
		p.drawText(QRectF(card.left() + 10, card.top() + 18, card.width() - 20, 16), Qt::AlignLeft | Qt::AlignVCenter,
			   ck.detail);
		y += 42;
	}

	y += 8;

	// 2. Column headers
	const int gap = 24;
	const qreal avail = std::max<qreal>(400.0, W - pad * 2 - gap * 3);
	const qreal colW = avail / 4.0;
	const qreal colX[4] = {
		static_cast<qreal>(pad),
		static_cast<qreal>(pad) + colW + gap,
		static_cast<qreal>(pad) + (colW + gap) * 2.0,
		static_cast<qreal>(pad) + (colW + gap) * 3.0,
	};
	const QString headers[4] = {
		QStringLiteral("1. 输入来源"),
		QStringLiteral("2. 混音器源"),
		QStringLiteral("3. 路由 / 监听滤镜"),
		QStringLiteral("4. 最终去向"),
	};

	p.setFont(fBody);
	p.setPen(cMuted);
	for (int i = 0; i < 4; ++i) {
		p.drawText(QRectF(colX[i], y, colW, 18), Qt::AlignLeft | Qt::AlignVCenter, headers[i]);
	}
	y += 22;

	if (m_sources.isEmpty()) {
		p.setPen(cMuted);
		p.drawText(QRectF(pad, y, W - pad * 2, 40), Qt::AlignCenter, QStringLiteral("当前场景暂无音频源"));
		return;
	}

	auto drawNode = [&](const QRectF &r, const QString &title, const QString &sub, const QColor &accent,
			    bool dimmed) {
		p.save();
		if (dimmed)
			p.setOpacity(0.45);
		p.setBrush(cCard);
		QColor bdr = cBorder;
		bdr.setAlpha(140);
		p.setPen(QPen(bdr, 1.0));
		p.drawRoundedRect(r, 8, 8);

		// Left accent bar
		p.setBrush(accent);
		p.setPen(Qt::NoPen);
		p.drawRoundedRect(QRectF(r.left() + 1, r.top() + 5, 3, r.height() - 10), 1.5, 1.5);

		QFontMetrics fmTitle(fTitle);
		QFontMetrics fmBody(fBody);
		const qreal textW = r.width() - 16;

		p.setFont(fTitle);
		p.setPen(cText);
		p.drawText(QRectF(r.left() + 10, r.top() + 5, textW, 17), Qt::AlignLeft | Qt::AlignVCenter,
			   fmTitle.elidedText(title, Qt::ElideRight, static_cast<int>(textW)));

		p.setFont(fBody);
		p.setPen(cMuted);
		p.drawText(QRectF(r.left() + 10, r.top() + 23, textW, 16), Qt::AlignLeft | Qt::AlignVCenter,
			   fmBody.elidedText(sub, Qt::ElideRight, static_cast<int>(textW)));
		p.restore();
	};

	const int nodeH = 44;
	const int rowStep = 54;
	int curY = y;

	// Track output node anchors (deduplicated)
	struct OutNode {
		QString key;
		QString title;
		QString sub;
		QColor accent;
		QRectF rect;
	};
	QVector<OutNode> outNodes;
	auto getOrAddOut = [&](const QString &key, const QString &title, const QString &sub,
			       const QColor &accent) -> QRectF {
		for (const auto &on : outNodes) {
			if (on.key == key)
				return on.rect;
		}
		OutNode on;
		on.key = key;
		on.title = title;
		on.sub = sub;
		on.accent = accent;
		on.rect = QRectF(colX[3], y + outNodes.size() * rowStep, colW, nodeH);
		outNodes.push_back(on);
		return on.rect;
	};

	struct PendingWire {
		QPointF a;
		QPointF b;
		QColor color;
		bool dashed;
	};
	QVector<PendingWire> wires;

	for (const auto &s : m_sources) {
		const int branches = std::max(1, (s.tracks.isEmpty() ? 0 : 1) + static_cast<int>(s.monitors.size()));
		const int groupH = branches * rowStep - (rowStep - nodeH);
		const qreal midY = curY + (groupH - nodeH) / 2.0;

		QRectF inRect(colX[0], midY, colW, nodeH);
		QRectF srcRect(colX[1], midY, colW, nodeH);

		drawNode(inRect, s.inputLabel, s.inputKind, cBlue, s.muted);

		QStringList trkStr;
		for (int t : s.tracks)
			trkStr.push_back(QString::number(t));
		QString srcSub = s.volDb + (s.muted ? QStringLiteral(" · 已静音") : QStringLiteral(" · 开启")) +
				 QStringLiteral(" · 轨 ") + (trkStr.isEmpty() ? QStringLiteral("无") : trkStr.join(','));
		drawNode(srcRect, s.name, srcSub, cViolet, s.muted);

		wires.push_back({QPointF(inRect.right(), inRect.center().y()),
				 QPointF(srcRect.left(), srcRect.center().y()), cBlue, s.muted});

		int branchY = curY;
		if (!s.tracks.isEmpty()) {
			QRectF fltRect(colX[2], branchY, colW, nodeH);
			QRectF outRect = getOrAddOut(QStringLiteral("__obs_tracks__"), QStringLiteral("OBS 推流 / 录制"),
						     QStringLiteral("观众与录像音轨"), cMint);
			drawNode(fltRect, QStringLiteral("主混音 → 音轨"),
				 s.volDb + QStringLiteral(" · 轨 ") + trkStr.join(','), cViolet, s.muted);
			wires.push_back({QPointF(srcRect.right(), srcRect.center().y()),
					 QPointF(fltRect.left(), fltRect.center().y()), cViolet, s.muted});
			wires.push_back({QPointF(fltRect.right(), fltRect.center().y()),
					 QPointF(outRect.left(), outRect.center().y()), cMint, s.muted});
			branchY += rowStep;
		}

		for (const auto &am : s.monitors) {
			const bool off = !am.enabled || s.muted;
			const bool isVirtual = am.device.contains(QStringLiteral("cable"), Qt::CaseInsensitive);
			QColor wireCol = isVirtual ? cYellow : cPink;
			QRectF fltRect(colX[2], branchY, colW, nodeH);
			QRectF outRect = getOrAddOut(QStringLiteral("dev:") + am.device, am.device,
						     isVirtual ? QStringLiteral("虚拟声卡 / 腾讯会议")
							       : QStringLiteral("物理设备 / 监听"),
						     wireCol);
			QString sub = QStringLiteral("%1% (%2) · %3")
					      .arg(am.volPct, 0, 'f', 1)
					      .arg(am.volDb, am.linked ? QStringLiteral("已联动") : QStringLiteral("独立"));
			drawNode(fltRect, QStringLiteral("Audio Monitor · ") + am.name, sub, cPink, off);
			wires.push_back({QPointF(srcRect.right(), srcRect.center().y()),
					 QPointF(fltRect.left(), fltRect.center().y()), cPink, off});
			wires.push_back({QPointF(fltRect.right(), fltRect.center().y()),
					 QPointF(outRect.left(), outRect.center().y()), wireCol, off});
			branchY += rowStep;
		}

		curY += branches * rowStep;
	}

	// Draw output nodes
	for (const auto &on : outNodes) {
		drawNode(on.rect, on.title, on.sub, on.accent, false);
	}

	// Draw wires underneath? Paint order: redraw nodes after? To keep it ultra-clean, wires draw on top edge-to-edge (exact anchor points don't cross text).
	for (const auto &w : wires) {
		drawWire(p, w.a, w.b, w.color, w.dashed);
	}
}

AudioMapDock::AudioMapDock(QWidget *parent) : QWidget(parent)
{
	setObjectName(QStringLiteral("AudioMapDockWidget"));

	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(6, 6, 6, 6);
	root->setSpacing(6);

	auto *bar = new QHBoxLayout();
	bar->setContentsMargins(0, 0, 0, 0);
	m_statusLabel = new QLabel(QStringLiteral("正在扫描音频路由…"), this);
	auto *btn = new QPushButton(QStringLiteral("刷新"), this);
	btn->setFixedHeight(22);
	connect(btn, &QPushButton::clicked, this, &AudioMapDock::refresh);
	bar->addWidget(m_statusLabel, 1);
	bar->addWidget(btn, 0);
	root->addLayout(bar);

	m_scrollArea = new QScrollArea(this);
	m_scrollArea->setWidgetResizable(true);
	m_scrollArea->setFrameShape(QFrame::NoFrame);
	m_canvas = new AudioMapCanvas(m_scrollArea);
	m_scrollArea->setWidget(m_canvas);
	root->addWidget(m_scrollArea, 1);

	m_timer = new QTimer(this);
	m_timer->setInterval(1500);
	connect(m_timer, &QTimer::timeout, this, [this]() {
		if (isVisible())
			refresh();
	});
	m_timer->start();

	refresh();
}

void AudioMapDock::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	refresh();
}

void AudioMapDock::refresh()
{
	QVector<AudioSourceEntry> sources;
	const QHash<QString, QString> devMap = loadWindowsDeviceNames();
	EnumCtx ctx{&sources, &devMap};
	obs_enum_sources(enumSourceCallback, &ctx);

	const QVector<CheckItem> checks = runChecks(sources);
	int errs = 0;
	int warns = 0;
	for (const auto &ck : checks) {
		if (ck.level == 2)
			++errs;
		else if (ck.level == 1)
			++warns;
	}

	if (errs > 0)
		m_statusLabel->setText(QStringLiteral("发现 %1 项严重风险 · %2 个音频源").arg(errs).arg(sources.size()));
	else if (warns > 0)
		m_statusLabel->setText(QStringLiteral("发现 %1 项提醒 · %2 个音频源").arg(warns).arg(sources.size()));
	else
		m_statusLabel->setText(QStringLiteral("全部正常 · %1 个音频源").arg(sources.size()));

	m_canvas->setData(sources, checks);
}

extern "C" void audio_map_init_dock(void)
{
	auto *mainWin = static_cast<QWidget *>(obs_frontend_get_main_window());
	if (!mainWin)
		return;
	auto *dock = new AudioMapDock(mainWin);
	obs_frontend_add_dock_by_id("AudioMapDock", obs_module_text("AudioMap"), dock);
}
