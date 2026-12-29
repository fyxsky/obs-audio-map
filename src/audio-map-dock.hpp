#pragma once

#include <QColor>
#include <QString>
#include <QVector>
#include <QWidget>

class QLabel;
class QPushButton;
class QScrollArea;
class QTimer;

struct AudioMonitorEntry {
	QString name;
	QString device;
	double volPct = 100.0;
	QString volDb;
	bool enabled = true;
	bool linked = false;
};

struct AudioSourceEntry {
	QString name;
	QString sourceId;
	QString inputLabel;
	QString inputKind;
	double volAmp = 1.0;
	QString volDb;
	bool muted = false;
	bool isDesktop = false;
	int monitoringType = 0;
	QVector<int> tracks;
	QVector<AudioMonitorEntry> monitors;
};

struct CheckItem {
	int level = 0; // 0 = ok, 1 = warn, 2 = error
	QString title;
	QString detail;
};

class AudioMapCanvas : public QWidget {
	Q_OBJECT

public:
	explicit AudioMapCanvas(QWidget *parent = nullptr);
	void setSources(const QVector<AudioSourceEntry> &sources);

protected:
	void paintEvent(QPaintEvent *event) override;

private:
	QVector<AudioSourceEntry> m_sources;
	int computeRequiredHeight() const;
};

class AudioMapDock : public QWidget {
	Q_OBJECT

public:
	explicit AudioMapDock(QWidget *parent = nullptr);
	~AudioMapDock() override = default;

public slots:
	void refresh();

protected:
	void showEvent(QShowEvent *event) override;
	void paintEvent(QPaintEvent *event) override;

private:
	QLabel *m_banner = nullptr;
	QPushButton *m_refreshBtn = nullptr;
	QScrollArea *m_scrollArea = nullptr;
	AudioMapCanvas *m_canvas = nullptr;
	QTimer *m_timer = nullptr;
};

extern "C" void audio_map_init_dock(void);
