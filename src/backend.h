#pragma once

#include <QHash>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

// Polls nvidia-smi once a second and exposes the parsed rows. The user
// explicitly wanted `watch -n 1 nvidia-smi ...`, so polling is the job here:
// skipping a tick while the last call is still running keeps it bounded.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList gpus READ gpus NOTIFY gpusChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QString lastUpdated READ lastUpdated NOTIFY lastUpdatedChanged)
    Q_PROPERTY(bool paused READ paused WRITE setPaused NOTIFY pausedChanged)
    Q_PROPERTY(bool anyAlerting READ anyAlerting NOTIFY alertStateChanged)
    Q_PROPERTY(QVariantMap thresholds READ thresholdsMap NOTIFY thresholdsChanged)
    Q_PROPERTY(double defaultThreshold READ defaultThreshold CONSTANT)

public:
    explicit Backend(QObject *parent = nullptr);
    ~Backend() override;

    QVariantList gpus() const { return m_gpus; }
    QString error() const { return m_error; }
    QString lastUpdated() const { return m_lastUpdated; }
    bool paused() const { return m_paused; }
    void setPaused(bool paused);

    bool anyAlerting() const { return !m_alertingUuids.isEmpty(); }
    QVariantMap thresholdsMap() const;
    double defaultThreshold() const { return kDefaultThreshold; }

    // The one threshold a GPU uses when it has no override.
    static constexpr double kDefaultThreshold = 80.0;
    // Degrees below the threshold at which an alert clears, so a card
    // sitting right on the line doesn't flicker on and off every poll.
    static constexpr double kHysteresis = 3.0;

    // Tests inject a fake nvidia-smi. Call before start().
    void setCommand(const QString &program, const QStringList &args);
    // Tests write config to a temp dir instead of the user's own.
    void setConfigPath(const QString &path);

    // The periodic poll is off until start(); keeps construction cheap for tests.
    Q_INVOKABLE void start();
    Q_INVOKABLE void primaryAction(); // toggles paused
    Q_INVOKABLE void refreshNow();
    Q_INVOKABLE void setThreshold(const QString &uuid, double celsius);
    Q_INVOKABLE double thresholdFor(const QString &uuid) const;

    // Exposed so tests can check the parser without a subprocess.
    static QVariantList parseCsv(const QString &csv, QString *error = nullptr);

signals:
    void gpusChanged();
    void errorChanged();
    void lastUpdatedChanged();
    void pausedChanged();
    void thresholdsChanged();
    void alertStateChanged();
    // Fires once when a card crosses from below to above its threshold, and
    // once when it clears (with hysteresis). main.cpp wires these to the
    // tray's showMessage and the beep.
    void alertTriggered(const QString &uuid, const QString &name, double celsius, double threshold);
    void alertCleared(const QString &uuid, const QString &name);

private:
    void poll();
    void onFinished(int code, QProcess::ExitStatus status);
    void loadConfig();
    void saveConfig();
    void applyAlerts();   // tags m_gpus and emits triggered/cleared signals

    QString m_program;
    QStringList m_args;
    QVariantList m_gpus;
    QString m_error;
    QString m_lastUpdated;
    bool m_paused = false;
    QTimer m_timer;
    QProcess m_process;

    QString m_configPath;                  // set by loadConfig or setConfigPath
    QHash<QString, double> m_thresholds;   // uuid -> override, if any
    QSet<QString> m_alertingUuids;         // UUIDs currently over threshold
};
