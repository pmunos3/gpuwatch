#pragma once

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include "gpusource.h"

// Polls one or more nvidia-smi sources once a second and exposes the merged
// rows. The first source is always the local machine; extra sources come from
// the `hosts` list in config.json and run `ssh <alias> nvidia-smi` so a card
// on another box shows up as just another row with its host name stamped on
// it. Thresholds are keyed by UUID (globally unique in NVIDIA land) so an
// override follows a card across machines.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList gpus READ gpus NOTIFY gpusChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QString lastUpdated READ lastUpdated NOTIFY lastUpdatedChanged)
    // Exposed so QML can show the version pill + About dialog without
    // reading QCoreApplication::applicationVersion via a context setter.
    Q_PROPERTY(QString appVersion READ appVersion CONSTANT)
    Q_PROPERTY(bool paused READ paused WRITE setPaused NOTIFY pausedChanged)
    // Silences the audible beep on a temperature alert. Desktop
    // notification and the red card border still fire — this only mutes
    // the sound. Persisted to config.json so it survives a restart.
    Q_PROPERTY(bool audibleAlertsMuted READ audibleAlertsMuted
               WRITE setAudibleAlertsMuted NOTIFY audibleAlertsMutedChanged)
    Q_PROPERTY(bool anyAlerting READ anyAlerting NOTIFY alertStateChanged)
    // Legacy: temperature-only threshold map, kept for existing QML
    // bindings and tests. Prefer thresholdsAll() going forward, which
    // returns every axis — temp, fanPct, powerPct, utilPct.
    Q_PROPERTY(QVariantMap thresholds READ thresholdsMap NOTIFY thresholdsChanged)
    // Per-axis thresholds, keyed by UUID → {temp, fanPct, powerPct, utilPct}.
    // Values missing from a card's entry fall back to their defaults.
    Q_PROPERTY(QVariantMap thresholdsAll READ thresholdsAll NOTIFY thresholdsChanged)
    Q_PROPERTY(double defaultThreshold READ defaultThreshold CONSTANT)
    Q_PROPERTY(QVariantMap defaultThresholds READ defaultThresholds CONSTANT)
    // UUID of the GPU recommended for a new workload (lowest current
    // load across temp/util/VRAM/fan). Empty when no GPUs are reporting.
    Q_PROPERTY(QString recommendedGpu READ recommendedGpu NOTIFY recommendedGpuChanged)
    Q_PROPERTY(QVariantList hosts READ hosts NOTIFY hostsChanged)

public:
    explicit Backend(QObject *parent = nullptr);
    ~Backend() override;

    QVariantList gpus() const { return m_gpus; }
    QString error() const { return m_error; }
    QString lastUpdated() const { return m_lastUpdated; }
    QString appVersion() const { return QCoreApplication::applicationVersion(); }
    bool paused() const { return m_paused; }
    void setPaused(bool paused);

    bool audibleAlertsMuted() const;
    void setAudibleAlertsMuted(bool muted);

    // Mute the beep for `seconds` from now. Useful for the "I'm working on
    // the cooling right now, stop screaming at me" case. Expires back to
    // the permanent-mute state when the deadline passes.
    Q_INVOKABLE void muteFor(int seconds);
    // Mute the beep until every monitored card drops back below its
    // threshold. The red border and desktop notification still fire, so
    // the user doesn't lose track — this just stops the audio while the
    // event works itself out.
    Q_INVOKABLE void muteUntilCleared();
    // Clear every form of mute — permanent, timed, and until-cleared.
    Q_INVOKABLE void clearMute();
    // Seconds remaining on a timed mute, or 0 if none / already expired.
    // Lets QML render "Muted (14:32 left)" without a second QTimer.
    Q_INVOKABLE int muteSecondsRemaining() const;

    bool anyAlerting() const { return !m_alertingUuids.isEmpty(); }
    QVariantMap thresholdsMap() const;
    QVariantMap thresholdsAll() const;
    QVariantMap defaultThresholds() const;
    double defaultThreshold() const { return kDefaultTempC; }
    QString recommendedGpu() const { return m_recommendedUuid; }

    // Per-axis defaults. Temperature stays at 80 °C (the long-lived
    // alert ceiling). Fan 90 %, power 95 % of TDP, util 95 % mirror
    // what most dashboards warn at before a workload redistributes.
    static constexpr double kDefaultTempC    = 80.0;
    static constexpr double kDefaultFanPct   = 90.0;
    static constexpr double kDefaultPowerPct = 95.0;
    static constexpr double kDefaultUtilPct  = 95.0;
    // Legacy alias; older QML/tests still reference kDefaultThreshold.
    static constexpr double kDefaultThreshold = kDefaultTempC;
    static constexpr double kHysteresis = 3.0;
    // How many samples to keep for the per-GPU sparkline. One per second, so
    // 60 covers the last minute — enough to see a ramp or a spike without
    // blowing up the row with chart pixels.
    static constexpr int kHistorySize = 60;

    // Tests inject a fake nvidia-smi — routed to the local source.
    void setCommand(const QString &program, const QStringList &args);
    void setConfigPath(const QString &path);

    Q_INVOKABLE void start();
    Q_INVOKABLE void primaryAction();  // toggles paused
    Q_INVOKABLE void refreshNow();
    // Legacy convenience — sets only the temperature axis.
    Q_INVOKABLE void setThreshold(const QString &uuid, double celsius);
    Q_INVOKABLE double thresholdFor(const QString &uuid) const;
    // Per-axis set/get. `axis` is one of "temp", "fanPct", "powerPct",
    // "utilPct"; any other value is ignored. A setAxis that lands on
    // its default removes the override. resetThresholds clears every
    // axis for a UUID.
    Q_INVOKABLE void setThresholdAxis(const QString &uuid, const QString &axis, double value);
    Q_INVOKABLE double thresholdAxis(const QString &uuid, const QString &axis) const;
    Q_INVOKABLE void resetThresholds(const QString &uuid);

    // Remote hosts over SSH. displayName defaults to alias when empty.
    Q_INVOKABLE void addHost(const QString &alias, const QString &displayName = QString());
    Q_INVOKABLE void removeHost(const QString &id);
    Q_INVOKABLE void renameHost(const QString &id, const QString &displayName);
    QVariantList hosts() const;  // [{id, kind: "local"|"ssh", alias, displayName, status, lastSeenMs, error}]

    static QVariantList parseCsv(const QString &csv, QString *error = nullptr);
    static QVariantList parseComputeApps(const QString &csv);
    // Parse one frame of `intel_gpu_top -J` into the normalized row schema.
    // Returns a single-row list (one iGPU per frame) or empty on failure.
    static QVariantList parseIntelGpuTop(const QByteArray &frameJson);

    // Parse one `rocm-smi -j` dump into the normalized row schema.
    // rocm-smi prints a single JSON object keyed by "card0", "card1", ...;
    // each card becomes one row. Empty list on malformed input.
    static QVariantList parseRocmSmi(const QByteArray &frameJson);

    // Parse one `rocm-smi --showpids -j` dump into the compute-apps row
    // schema. Each PID-keyed entry becomes a row with pid, name and
    // memoryUsed ("N MiB"). uuid is left empty — the caller stamps it
    // from the matching metrics row (by card index when the dump carries
    // one, otherwise the first local card).
    static QVariantList parseRocmPids(const QByteArray &frameJson);

    // Default args used for every source. The caller (tests) can override via
    // setCommand; sources built from config use these.
    static QStringList defaultQueryArgs();

    // Vendor GPUs this machine has usable tooling for (nvidia-smi for
    // NVIDIA, intel_gpu_top for Intel, rocm-smi for AMD). Returns an empty
    // list on a machine with none of them.
    static QList<GpuSource::Vendor> detectLocalVendors();

    // Prometheus exporter settings persisted in config.json. 0 port means
    // disabled. loadConfig/saveConfig round-trip these; the CLI flags in
    // main.cpp read them for their default and persist any override.
    quint16 prometheusPort() const { return m_prometheusPort; }

    // Open a per-poll log file. Written one row per gpusChanged tick,
    // one line per GPU, CSV or JSON Lines by extension (`.jsonl` → JSON,
    // anything else → CSV). Appends if the file exists; a header row is
    // written to a brand-new CSV. Pass an empty path to close. Returns
    // the error text, empty on success.
    QString openLog(const QString &path);

    // History: last ~15 min of temp/util/power/mem per GPU, so the
    // History popup can show a longer window than the on-card sparkline.
    // One sample per gpusChanged tick, ring-buffered (≈15 min at 1 Hz).
    Q_INVOKABLE QVariantList history(const QString &uuid) const;
    QString prometheusListen() const { return m_prometheusListen; }
    void setPrometheusConfig(quint16 port, const QString &listen);

signals:
    void gpusChanged();
    void errorChanged();
    void lastUpdatedChanged();
    void pausedChanged();
    void audibleAlertsMutedChanged();
    void thresholdsChanged();
    void alertStateChanged();
    // Emitted when a card crosses its temperature threshold. Kept for
    // backwards compatibility — a per-axis alert sender is on
    // alertTriggeredAxis.
    void alertTriggered(const QString &uuid, const QString &name, double celsius, double threshold);
    void alertCleared(const QString &uuid, const QString &name);
    // Emitted when any axis (temp, fanPct, powerPct, utilPct) crosses
    // for a card. value/threshold carry that axis's reading.
    void alertTriggeredAxis(const QString &uuid, const QString &name, const QString &axis,
                            double value, double threshold);
    void alertClearedAxis(const QString &uuid, const QString &name, const QString &axis);
    void hostsChanged();
    void recommendedGpuChanged();

private:
    void loadConfig();
    void saveConfig();
    void aggregate();     // merge rows from every source into m_gpus
    void applyAlerts();   // tags m_gpus and emits triggered/cleared signals
    void connectSource(GpuSource *src);
    // Create one SSH source per listed vendor and connect them. Returns
    // the first source created (used for the initial start() kick).
    GpuSource *addSshSources(const QString &alias, const QString &displayName,
                             const QList<GpuSource::Vendor> &vendors);

    // Ask a remote host over SSH which GPU vendors it has usable tooling
    // for. One blocking SSH call with a short timeout; returns the
    // detected vendors, or an empty list if the host is unreachable or
    // has nothing we can poll. Caller is responsible for falling back to
    // a sensible default (NVIDIA) when the result is empty.
    static QList<GpuSource::Vendor> probeSshVendors(const QString &alias);
    GpuSource *localSource() const;

    QList<GpuSource *> m_sources;  // index 0 is always the local source
    QVariantList m_gpus;
    QString m_error;
    QString m_lastUpdated;
    bool m_paused = false;
    bool m_audibleAlertsMuted = false;
    qint64 m_audibleMuteUntilMs = 0;   // 0 = no timed mute
    bool m_audibleMuteUntilCleared = false;
    QTimer m_muteExpiryTimer;
    bool m_started = false;

    QString m_configPath;
    // Per-UUID per-axis thresholds. Inner key is one of the axis
    // slugs (see kAxisNames in backend.cpp). An axis entry missing
    // from the inner hash means "use the default for that axis".
    QHash<QString, QHash<QString, double>> m_thresholds;
    // Updates m_recommendedUuid from the current m_gpus snapshot and
    // emits recommendedGpuChanged when it shifts. Called from the
    // end of aggregate().
    void updateRecommendedGpu();
    QString m_recommendedUuid;
    // Tracks (uuid, axis) pairs currently alerting so we can diff
    // across ticks and fire alertTriggeredAxis / alertClearedAxis.
    QSet<QString> m_alertingAxisKeys;  // "<uuid>|<axis>"
    // Prometheus settings. loadConfig overwrites these from disk; main.cpp
    // reads them to decide whether to spin up PrometheusServer.
    quint16 m_prometheusPort = 0;
    QFile m_logFile;
    bool m_logIsJson = false;

    // Per-UUID long-history ring (separate from the on-card sparkline
    // history above). Each sample is {t,temp,util,power,memUsed}.
    // QHash of QVariantList is easy to hand through a Q_INVOKABLE
    // return without any wrapping.
    static constexpr int kLongHistoryMax = 15 * 60;  // 15 min at 1 Hz
    QHash<QString, QVariantList> m_longHistory;
    void appendLongHistory();
    QString m_prometheusListen = QStringLiteral("127.0.0.1");
    QSet<QString> m_alertingUuids;

    // Per-UUID rolling samples for the sparkline.
    struct History {
        QList<double> temps;
        QList<double> utils;
        QList<double> powers;
    };
    QHash<QString, History> m_history;
};
