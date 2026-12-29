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
#include <QPalette>
#include <QPushButton>
#include <QScrollArea>
#include <QShowEvent>
#include <QStyle>
#include <QStyleOption>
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
			checks.push_back({1, QStringLiteral("%1 开启了原生监听").arg(s.name),
					  QStringLiteral("建议在高级音频属性中关闭监听，避免延迟与双重人声。")});
		}

		QHash<QString, int> targetCounts;
		for (const auto &am : s.monitors) {
			if (!am.enabled)
				continue;
			const QString key = am.device.toLower();
			targetCounts[key] = targetCounts.value(key, 0) + 1;

			if (am.linked && db > -900.0 && std::fabs(db) > 0.5) {
				checks.push_back({1, QStringLiteral("%1 监听已联动源音量").arg(s.name),
						  QStringLiteral("源推子为 %1，会连带拉动监听输出。").arg(s.volDb)});
			}
			if (isMic && key.contains(QStringLiteral("ssl"))) {
				checks.push_back({2, QStringLiteral("%1 监听送往 SSL 2（重影）").arg(s.name),
						  QStringLiteral("会与硬件 Monitor Mix 叠音产生延迟重影。")});
			}
		}

		for (auto it = targetCounts.constBegin(); it != targetCounts.constEnd(); ++it) {
			if (it.value() > 1) {
				checks.push_back({2, QStringLiteral("%1 有 %2 个重复监听").arg(s.name).arg(it.value()),
						  QStringLiteral("重复送往同一设备会导致叠音翻倍。")});
			}
		}

		if (isMic && !s.muted && db < -15.0) {
			checks.push_back({1, QStringLiteral("%1 音量偏低").arg(s.name),
					  QStringLiteral("当前 %1，观众端人声可能过小。").arg(s.volDb)});
		}

		if (s.tracks.isEmpty() && !s.muted) {
			checks.push_back({1, QStringLiteral("%1 未勾选音轨").arg(s.name),
					  QStringLiteral("该音频源不会进入推流或录制。")});
		}
	}

	if (checks.isEmpty()) {
		checks.push_back({0, QStringLiteral("全部检查通过"),
				  QStringLiteral("无回声、无重复监听、无原生监听冲突、音量正常")});
	}

	return checks;
}

void drawWire(QPainter &p, const QPointF &a, const QPointF &b, const QColor &color, bool dashed)
{
	QPainterPath path;
	const qreal dx = std::max<qreal>(26.0, (b.x() - a.x()) * 0.5);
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
	setMinimumWidth(620);
}

void AudioMapCanvas::setSources(const QVector<AudioSourceEntry> &sources)
{
	m_sources = sources;
	setMinimumHeight(computeRequiredHeight());
	update();
}

int AudioMapCanvas::computeRequiredHeight() const
{
	int routeRows = 0;
	for (const auto &s : m_sources) {
		const bool hasNativeMon = (s.monitoringType != 0);
		const bool monOnly = (s.monitoringType == 1);
		const bool showTrack = !s.tracks.isEmpty() && !monOnly;
		int branches = (showTrack ? 1 : 0) + (hasNativeMon ? 1 : 0) + static_cast<int>(s.monitors.size());
		routeRows += std::max(1, branches);
	}
	return std::max(130, 28 + std::max(1, routeRows) * 52 + 8);
}

void AudioMapCanvas::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing, true);
	p.setRenderHint(QPainter::TextAntialiasing, true);

	const int W = width();
	const int pad = 8;

	const QPalette pal = palette();
	const QColor winBg = pal.color(QPalette::Window);
	const bool isDark = winBg.lightness() < 128;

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

	QFont fTitle = font();
	fTitle.setPointSize(9);
	fTitle.setBold(true);

	QFont fBody = font();
	fBody.setPointSize(8);
	fBody.setBold(false);

	int y = 2;

	// Column headers
	const int gap = 22;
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

		p.setBrush(accent);
		p.setPen(Qt::NoPen);
		p.drawRoundedRect(QRectF(r.left() + 1, r.top() + 5, 3, r.height() - 10), 1.5, 1.5);

		QFontMetrics fmTitle(fTitle);
		QFontMetrics fmBody(fBody);
		const qreal textW = r.width() - 16;

		p.setFont(fTitle);
		p.setPen(cText);
		p.drawText(QRectF(r.left() + 10, r.top() + 4, textW, 17), Qt::AlignLeft | Qt::AlignVCenter,
			   fmTitle.elidedText(title, Qt::ElideRight, static_cast<int>(textW)));

		p.setFont(fBody);
		p.setPen(cMuted);
		p.drawText(QRectF(r.left() + 10, r.top() + 22, textW, 16), Qt::AlignLeft | Qt::AlignVCenter,
			   fmBody.elidedText(sub, Qt::ElideRight, static_cast<int>(textW)));
		p.restore();
	};

	const int nodeH = 42;
	const int rowStep = 50;
	int curY = y;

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

	const char *monNameRaw = nullptr;
	const char *monIdRaw = nullptr;
	obs_get_audio_monitoring_device(&monNameRaw, &monIdRaw);
	const QString globalMonDevice = (monNameRaw && monNameRaw[0] != '\0')
						? QString::fromUtf8(monNameRaw)
						: ((monIdRaw && monIdRaw[0] != '\0') ? QString::fromUtf8(monIdRaw)
										     : QStringLiteral("默认监听设备"));

	for (const auto &s : m_sources) {
		const bool hasNativeMon = (s.monitoringType != 0);
		const bool monOnly = (s.monitoringType == 1);
		const bool showTrack = !s.tracks.isEmpty() && !monOnly;
		const int branches =
			std::max(1, (showTrack ? 1 : 0) + (hasNativeMon ? 1 : 0) + static_cast<int>(s.monitors.size()));
		const int groupH = branches * rowStep - (rowStep - nodeH);
		const qreal midY = curY + (groupH - nodeH) / 2.0;

		QRectF inRect(colX[0], midY, colW, nodeH);
		QRectF srcRect(colX[1], midY, colW, nodeH);

		drawNode(inRect, s.inputLabel, s.inputKind, cBlue, s.muted);

		QStringList trkStr;
		for (int t : s.tracks)
			trkStr.push_back(QString::number(t));
		// No dB value in mixer source node
		QString srcSub = (s.muted ? QStringLiteral("已静音") : QStringLiteral("开启")) +
				 QStringLiteral(" · 轨 ") + (trkStr.isEmpty() ? QStringLiteral("无") : trkStr.join(','));
		drawNode(srcRect, s.name, srcSub, cViolet, s.muted);

		wires.push_back({QPointF(inRect.right(), inRect.center().y()),
				 QPointF(srcRect.left(), srcRect.center().y()), cBlue, s.muted});

		int branchY = curY;
		if (showTrack) {
			QRectF fltRect(colX[2], branchY, colW, nodeH);
			QRectF outRect = getOrAddOut(QStringLiteral("__obs_tracks__"),
						     QStringLiteral("推流/录像/监听"),
						     QStringLiteral("观众/录像音轨/监听音轨"), cMint);
			// No dB value in route node
			drawNode(fltRect, QStringLiteral("主混音 → 音轨"),
				 QStringLiteral("轨 ") + trkStr.join(','), cViolet, s.muted);
			wires.push_back({QPointF(srcRect.right(), srcRect.center().y()),
					 QPointF(fltRect.left(), fltRect.center().y()), cViolet, s.muted});
			wires.push_back({QPointF(fltRect.right(), fltRect.center().y()),
					 QPointF(outRect.left(), outRect.center().y()), cMint, s.muted});
			branchY += rowStep;
		}

		if (hasNativeMon) {
			QRectF fltRect(colX[2], branchY, colW, nodeH);
			QRectF outRect = getOrAddOut(QStringLiteral("dev:") + globalMonDevice, globalMonDevice,
						     QStringLiteral("OBS 原生监听设备"), cYellow);
			QString modeStr = monOnly ? QStringLiteral("仅监听（静音输出）")
						  : QStringLiteral("监听并输出");
			drawNode(fltRect, QStringLiteral("原生监听"), modeStr, cYellow, s.muted);
			wires.push_back({QPointF(srcRect.right(), srcRect.center().y()),
					 QPointF(fltRect.left(), fltRect.center().y()), cYellow, s.muted});
			wires.push_back({QPointF(fltRect.right(), fltRect.center().y()),
					 QPointF(outRect.left(), outRect.center().y()), cYellow, s.muted});
			branchY += rowStep;
		}

		for (const auto &am : s.monitors) {
			const bool off = !am.enabled || s.muted;
			const bool isVirtual = am.device.contains(QStringLiteral("cable"), Qt::CaseInsensitive);
			QColor wireCol = isVirtual ? cYellow : cPink;
			QRectF fltRect(colX[2], branchY, colW, nodeH);
			QRectF outRect = getOrAddOut(QStringLiteral("dev:") + am.device, am.device,
						     isVirtual ? QStringLiteral("虚拟声卡/其他应用")
							       : QStringLiteral("物理设备/监听"),
						     wireCol);
			// No dB value and direct Chinese filter name only
			QString sub = (am.enabled ? QStringLiteral("启用") : QStringLiteral("停用")) +
				      QStringLiteral(" · ") +
				      (am.linked ? QStringLiteral("已联动") : QStringLiteral("独立"));
			drawNode(fltRect, am.name, sub, cPink, off);
			wires.push_back({QPointF(srcRect.right(), srcRect.center().y()),
					 QPointF(fltRect.left(), fltRect.center().y()), cPink, off});
			wires.push_back({QPointF(fltRect.right(), fltRect.center().y()),
					 QPointF(outRect.left(), outRect.center().y()), wireCol, off});
			branchY += rowStep;
		}

		curY += branches * rowStep;
	}

	for (const auto &on : outNodes) {
		drawNode(on.rect, on.title, on.sub, on.accent, false);
	}

	for (const auto &w : wires) {
		drawWire(p, w.a, w.b, w.color, w.dashed);
	}
}

AudioMapDock::AudioMapDock(QWidget *parent) : QWidget(parent)
{
	setObjectName(QStringLiteral("AudioMapDockWidget"));
	setAttribute(Qt::WA_StyledBackground, true);

	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(6, 6, 6, 6);
	root->setSpacing(6);

	// Single top row: Check Banner + Refresh Button (same height)
	auto *bar = new QHBoxLayout();
	bar->setContentsMargins(0, 0, 0, 0);
	bar->setSpacing(8);

	m_banner = new QLabel(QStringLiteral("正在检查…"), this);
	m_banner->setFixedHeight(28);
	m_banner->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);

	m_refreshBtn = new QPushButton(QStringLiteral("刷新"), this);
	m_refreshBtn->setFixedHeight(28);
	connect(m_refreshBtn, &QPushButton::clicked, this, &AudioMapDock::refresh);

	bar->addWidget(m_banner, 1);
	bar->addWidget(m_refreshBtn, 0);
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

void AudioMapDock::paintEvent(QPaintEvent *)
{
	QStyleOption opt;
	opt.initFrom(this);
	QPainter p(this);
	style()->drawPrimitive(QStyle::PE_Widget, &opt, &p, this);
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
	int maxLevel = 0;
	QString firstTitle;
	QStringList tooltipLines;
	for (const auto &ck : checks) {
		if (ck.level == 2)
			++errs;
		else if (ck.level == 1)
			++warns;
		if (ck.level > maxLevel) {
			maxLevel = ck.level;
			firstTitle = ck.title;
		}
		tooltipLines.push_back(ck.title + QStringLiteral("：") + ck.detail);
	}

	QString summary;
	QString accentHex;
	QString bgRgba;
	if (maxLevel == 2) {
		accentHex = QStringLiteral("#FF5CA1");
		bgRgba = QStringLiteral("rgba(255, 0, 110, 34)");
		summary = errs == 1 ? firstTitle
				    : QStringLiteral("%1 项风险 · %2").arg(errs).arg(firstTitle);
	} else if (maxLevel == 1) {
		accentHex = QStringLiteral("#FFD147");
		bgRgba = QStringLiteral("rgba(255, 190, 11, 30)");
		summary = warns == 1 ? firstTitle
				     : QStringLiteral("%1 项提醒 · %2").arg(warns).arg(firstTitle);
	} else {
		accentHex = QStringLiteral("#06D6A0");
		bgRgba = QStringLiteral("rgba(6, 214, 160, 26)");
		summary = QStringLiteral("全部检查通过 · 无回声 / 无重复监听 / 音量正常");
	}

	m_banner->setStyleSheet(
		QStringLiteral("QLabel { background: %1; border: 1px solid %2; border-radius: 8px; "
			       "padding: 0px 10px; color: %2; font-weight: 600; font-size: 9pt; }")
			.arg(bgRgba, accentHex));
	m_banner->setToolTip(tooltipLines.join('\n'));

	QFontMetrics fm(m_banner->font());
	const int maxTextW = std::max(80, m_banner->width() - 24);
	m_banner->setText(fm.elidedText(summary, Qt::ElideRight, maxTextW));

	m_canvas->setSources(sources);
}

extern "C" void audio_map_init_dock(void)
{
	auto *mainWin = static_cast<QWidget *>(obs_frontend_get_main_window());
	if (!mainWin)
		return;
	auto *dock = new AudioMapDock(mainWin);
	obs_frontend_add_dock_by_id("AudioMapDock", obs_module_text("AudioMap"), dock);
}
