#include "backend.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QStandardPaths>

Backend::~Backend() {
    // Qt warns "QProcess: Destroyed while process is still running" otherwise.
    // Terminate politely, then force-kill if the process ignores it, so the
    // app (and the tests, under QT_QPA_PLATFORM=offscreen) exit cleanly.
    if (m_process.state() != QProcess::NotRunning) {
        m_process.terminate();
        if (!m_process.waitForFinished(500))
            m_process.kill();
        m_process.waitForFinished(500);
    }
}

Backend::Backend(QObject *parent) : QObject(parent) {
    m_program = "nvidia-smi";
    m_args = QStringList{
        "--query-gpu=index,name,temperature.gpu,power.draw,memory.total,memory.reserved,memory.free,memory.used,utilization.memory,utilization.gpu,uuid,serial,fan.speed,pci.bus_id",
        "--format=csv",
    };
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, &Backend::poll);
    connect(&m_process, &QProcess::finished, this, &Backend::onFinished);
    // QProcess also reports a failure to start through errorOccurred; funnel
    // both through onFinished so the error path is one piece of code.
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_process.state() == QProcess::NotRunning)
            onFinished(-1, QProcess::CrashExit);
    });
    loadConfig();
}

void Backend::setCommand(const QString &program, const QStringList &args) {
    m_program = program;
    m_args = args;
}

void Backend::setConfigPath(const QString &path) {
    m_configPath = path;
    m_thresholds.clear();
    loadConfig();
}

void Backend::setPaused(bool paused) {
    if (paused == m_paused)
        return;
    m_paused = paused;
    if (paused) {
        m_timer.stop();
    } else {
        m_timer.start();
        poll();
    }
    emit pausedChanged();
}

void Backend::start() {
    m_timer.start();
    poll();
}

void Backend::primaryAction() { setPaused(!m_paused); }

void Backend::refreshNow() { poll(); }

void Backend::poll() {
    if (m_process.state() != QProcess::NotRunning)
        return;
    m_process.start(m_program, m_args);
}

void Backend::onFinished(int code, QProcess::ExitStatus status) {
    const QString out = QString::fromUtf8(m_process.readAllStandardOutput());
    const QString err = QString::fromUtf8(m_process.readAllStandardError()).trimmed();
    if (status != QProcess::NormalExit || code != 0) {
        m_error = err.isEmpty() ? tr("nvidia-smi failed (exit %1)").arg(code) : err;
        emit errorChanged();
        return;
    }
    QString parseError;
    const QVariantList rows = parseCsv(out, &parseError);
    if (!parseError.isEmpty()) {
        m_error = parseError;
        emit errorChanged();
        return;
    }
    m_gpus = rows;
    applyAlerts();
    emit gpusChanged();
    if (!m_error.isEmpty()) {
        m_error.clear();
        emit errorChanged();
    }
    m_lastUpdated = QLocale().toString(QDateTime::currentDateTime().time(), QLocale::LongFormat);
    emit lastUpdatedChanged();
}

QVariantList Backend::parseCsv(const QString &csv, QString *error) {
    QVariantList rows;
    const QStringList lines = csv.split('\n', Qt::SkipEmptyParts);
    if (lines.size() < 2) {
        if (error)
            *error = tr("nvidia-smi returned no GPU rows");
        return rows;
    }
    const auto num = [](const QString &field) {
        static const QRegularExpression nonNumeric("[^0-9.]+");
        QString t = field;
        t.remove(nonNumeric);
        bool ok = false;
        const double v = t.toDouble(&ok);
        return ok ? v : 0.0;
    };
    for (int i = 1; i < lines.size(); ++i) {
        const QStringList fields = lines[i].split(',');
        if (fields.size() < 10)
            continue;
        QVariantMap row;
        const auto f = [&](int k) { return fields[k].trimmed(); };
        row["index"] = f(0);
        row["name"] = f(1);
        row["temperature"] = f(2);
        row["power"] = f(3);
        row["memoryTotal"] = f(4);
        row["memoryReserved"] = f(5);
        row["memoryFree"] = f(6);
        row["memoryUsed"] = f(7);
        row["utilMemory"] = f(8);
        row["utilGpu"] = f(9);
        row["uuid"] = fields.size() > 10 ? f(10) : QString();
        row["serial"] = fields.size() > 11 ? f(11) : QString();
        row["fan"] = fields.size() > 12 ? f(12) : QString();
        row["pci"] = fields.size() > 13 ? f(13) : QString();
        row["memoryUsedMiB"] = num(f(7));
        row["memoryTotalMiB"] = num(f(4));
        row["utilGpuPct"] = num(f(9));
        row["fanPct"] = (fields.size() > 12 && f(12) != "[N/A]") ? num(f(12)) : -1.0;
        row["tempCelsius"] = num(f(2));  // used by applyAlerts and the view
        rows.append(row);
    }
    return rows;
}

void Backend::applyAlerts() {
    // Decide each GPU's alert state with hysteresis: a card over its
    // threshold starts alerting; it only stops once it drops below
    // threshold - kHysteresis, so a sensor bouncing on the line doesn't
    // trigger a notification storm.
    QSet<QString> nowAlerting;
    for (int i = 0; i < m_gpus.size(); ++i) {
        QVariantMap row = m_gpus[i].toMap();
        const QString uuid = row.value("uuid").toString();
        const double temp = row.value("tempCelsius").toDouble();
        const double threshold = thresholdFor(uuid);
        const bool wasAlerting = m_alertingUuids.contains(uuid);
        bool alerting;
        if (wasAlerting)
            alerting = temp > (threshold - kHysteresis);
        else
            alerting = temp > threshold;
        row["tempAlert"] = alerting;
        row["threshold"] = threshold;
        m_gpus[i] = row;
        if (alerting)
            nowAlerting.insert(uuid);
    }

    // Fire crossing signals for the differences.
    const QSet<QString> previous = m_alertingUuids;
    const bool wasAny = !previous.isEmpty();
    for (const QVariant &v : std::as_const(m_gpus)) {
        const QVariantMap row = v.toMap();
        const QString uuid = row.value("uuid").toString();
        const QString name = row.value("name").toString();
        const bool now = nowAlerting.contains(uuid);
        const bool before = previous.contains(uuid);
        if (now && !before)
            emit alertTriggered(uuid, name, row.value("tempCelsius").toDouble(),
                                row.value("threshold").toDouble());
        else if (!now && before)
            emit alertCleared(uuid, name);
    }
    m_alertingUuids = nowAlerting;
    if (wasAny != !nowAlerting.isEmpty())
        emit alertStateChanged();
}

double Backend::thresholdFor(const QString &uuid) const {
    const auto it = m_thresholds.constFind(uuid);
    return it == m_thresholds.constEnd() ? kDefaultThreshold : *it;
}

QVariantMap Backend::thresholdsMap() const {
    QVariantMap m;
    for (auto it = m_thresholds.constBegin(); it != m_thresholds.constEnd(); ++it)
        m.insert(it.key(), it.value());
    return m;
}

void Backend::setThreshold(const QString &uuid, double celsius) {
    if (uuid.isEmpty())
        return;
    const double v = std::clamp(celsius, 30.0, 110.0);
    if (!m_thresholds.contains(uuid) && qFuzzyCompare(v, kDefaultThreshold))
        return;  // storing the default would just bloat the config
    m_thresholds.insert(uuid, v);
    emit thresholdsChanged();
    saveConfig();
    // Re-evaluate at once so the view and any alert state follow the new
    // threshold without waiting for the next poll.
    if (!m_gpus.isEmpty()) {
        applyAlerts();
        emit gpusChanged();
    }
}

void Backend::loadConfig() {
    if (m_configPath.isEmpty()) {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
        m_configPath = dir + "/config.json";
    }
    QFile f(m_configPath);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    const QJsonObject root = doc.object();
    const QJsonObject thresholds = root.value("thresholds").toObject();
    m_thresholds.clear();
    for (auto it = thresholds.begin(); it != thresholds.end(); ++it) {
        // Clamp values in case someone hand-edited the config; an out-of-range
        // number would otherwise live in the map and skew the SpinBox.
        const double v = std::clamp(it.value().toDouble(kDefaultThreshold), 30.0, 110.0);
        m_thresholds.insert(it.key(), v);
    }
}

void Backend::saveConfig() {
    if (m_configPath.isEmpty())
        return;
    QDir().mkpath(QFileInfo(m_configPath).absolutePath());
    QJsonObject thresholds;
    for (auto it = m_thresholds.constBegin(); it != m_thresholds.constEnd(); ++it)
        thresholds.insert(it.key(), it.value());
    QJsonObject root;
    root.insert("thresholds", thresholds);
    QFile f(m_configPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
}
