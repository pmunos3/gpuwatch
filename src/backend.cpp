#include "backend.h"

#include <cmath>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QStandardPaths>

#include "gpusource.h"

Backend::~Backend() {
    // GpuSource destructors terminate their own QProcess, but clean up the
    // list here anyway so ~QObject doesn't race with pending signals.
    qDeleteAll(m_sources);
    m_sources.clear();
}

QStringList Backend::defaultQueryArgs() {
    return {
        "--query-gpu=index,name,temperature.gpu,power.draw,memory.total,memory.reserved,memory.free,memory.used,utilization.memory,utilization.gpu,uuid,serial,fan.speed,pci.bus_id",
        "--format=csv",
    };
}

namespace {
// rocm-smi -j returns every numeric value as a JSON string, not a number.
// This pulls a double out of a JSON value regardless of the container type,
// returning qQNaN() for "N/A", "Not Supported", empty, or missing.
double rocmNum(const QJsonValue &v) {
    if (v.isDouble()) return v.toDouble();
    const QString s = v.toString().trimmed();
    if (s.isEmpty() || s.compare("N/A", Qt::CaseInsensitive) == 0
            || s.startsWith("Not", Qt::CaseInsensitive))
        return qQNaN();
    bool ok = false;
    const double d = s.toDouble(&ok);
    return ok ? d : qQNaN();
}

// rocm-smi's VRAM fields are plain byte counts as strings. Format them the
// way NVIDIA's nvidia-smi output prints memory ("1234 MiB") so the QML
// labels downstream show a consistent unit across vendors.
QString bytesToMiBString(double bytes) {
    if (!std::isfinite(bytes)) return QStringLiteral("[N/A]");
    return QString("%1 MiB").arg(qint64(bytes / (1024.0 * 1024.0)));
}

// Scan an rocm-smi card object for the first key that starts with `prefix`
// and return its value. rocm-smi has version drift in its key names
// (e.g. "Temperature (Sensor edge) (C)" vs older variants), so this picks
// up whichever variant is present.
QJsonValue rocmFirstMatching(const QJsonObject &card, const QString &prefix) {
    for (auto it = card.constBegin(); it != card.constEnd(); ++it) {
        if (it.key().startsWith(prefix, Qt::CaseInsensitive))
            return it.value();
    }
    return QJsonValue(QJsonValue::Undefined);
}
}  // namespace

QVariantList Backend::parseRocmSmi(const QByteArray &frameJson) {
    // rocm-smi -j emits a single top-level object keyed by "card0",
    // "card1", etc. Each card's value is itself an object of field strings.
    // We skip non-card keys (rocm-smi occasionally adds a "system"
    // meta-entry); each card becomes one normalized row in the output list.
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(frameJson, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    const QJsonObject root = doc.object();

    QVariantList rows;
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        const QString key = it.key();
        if (!key.startsWith("card", Qt::CaseInsensitive))
            continue;
        if (!it.value().isObject())
            continue;
        const QJsonObject card = it.value().toObject();
        const int index = QStringView{key}.mid(4).toInt();

        QVariantMap row;
        row["index"] = index;

        // Name: prefer "Card series", then "Card model", then "Device Name".
        // Older rocm-smi uses one, newer uses another.
        QString name = card.value("Card series").toString();
        if (name.isEmpty()) name = card.value("Card model").toString();
        if (name.isEmpty()) name = card.value("Device Name").toString();
        if (name.isEmpty()) name = QStringLiteral("AMD GPU");
        row["name"] = name;

        // Temperature: edge sensor is the one that maps cleanly to the
        // NVIDIA "GPU temp" people are used to seeing.
        const double tempC = rocmNum(rocmFirstMatching(card, "Temperature (Sensor edge)"));
        if (std::isfinite(tempC)) {
            row["tempCelsius"] = tempC;
            row["temperature"] = QString::number(tempC, 'f', 2);
        } else {
            row["tempCelsius"] = 0.0;
            row["temperature"] = QString();
        }

        // Power: "Average Graphics Package Power (W)" on newer rocm-smi,
        // "Current Socket Graphics Package Power (W)" / "Average GPU Power"
        // on older ones. Pick the first matching variant.
        double powerW = rocmNum(rocmFirstMatching(card, "Average Graphics Package Power"));
        if (!std::isfinite(powerW))
            powerW = rocmNum(rocmFirstMatching(card, "Current Socket Graphics Package Power"));
        if (!std::isfinite(powerW))
            powerW = rocmNum(rocmFirstMatching(card, "Average GPU Power"));
        row["power"] = std::isfinite(powerW)
            ? QString("%1 W").arg(QString::number(powerW, 'f', 2))
            : QString();

        // VRAM: bytes, formatted MiB to match NVIDIA output. Fields come
        // from --showmeminfo vram.
        const double vramTotal = rocmNum(card.value("VRAM Total Memory (B)"));
        const double vramUsed = rocmNum(card.value("VRAM Total Used Memory (B)"));
        row["memoryTotal"] = bytesToMiBString(vramTotal);
        row["memoryUsed"] = bytesToMiBString(vramUsed);
        row["memoryFree"] = std::isfinite(vramTotal) && std::isfinite(vramUsed)
            ? bytesToMiBString(vramTotal - vramUsed) : QStringLiteral("[N/A]");
        row["memoryReserved"] = QStringLiteral("[N/A]");
        row["memoryTotalMiB"] = std::isfinite(vramTotal)
            ? qint64(vramTotal / (1024.0 * 1024.0)) : 0;
        row["memoryUsedMiB"] = std::isfinite(vramUsed)
            ? qint64(vramUsed / (1024.0 * 1024.0)) : 0;

        // GPU utilization: "GPU use (%)" is the canonical key.
        const double util = rocmNum(card.value("GPU use (%)"));
        if (std::isfinite(util)) {
            row["utilGpuPct"] = util;
            row["utilGpu"] = QString("%1 %").arg(QString::number(util, 'f', 0));
        } else {
            row["utilGpuPct"] = 0.0;
            row["utilGpu"] = QStringLiteral("0 %");
        }

        // VRAM utilization percentage, if reported.
        const double memUtil = rocmNum(card.value("GPU Memory Allocated (VRAM%)"));
        row["utilMemory"] = std::isfinite(memUtil)
            ? QString("%1 %").arg(QString::number(memUtil, 'f', 0))
            : QStringLiteral("[N/A]");

        // UUID: "Unique ID" when present (hex string), otherwise let the
        // caller synthesize one from index + source id.
        const QString uniqueId = card.value("Unique ID").toString().trimmed();
        row["uuid"] = uniqueId;

        // Serial and PCI aren't exposed by rocm-smi in this flag set;
        // leave as N/A so the renderer treats them consistently with Intel.
        row["serial"] = QStringLiteral("[N/A]");
        row["fan"] = QString();
        row["fanPct"] = -1;
        row["pci"] = QStringLiteral("[N/A]");

        rows.append(row);
    }
    return rows;
}

QVariantList Backend::parseIntelGpuTop(const QByteArray &frameJson) {
    // Parses one `intel_gpu_top -J` frame into a single normalized row.
    // The frame is a JSON object with nested `period`, `frequency`, `power`,
    // `engines` sections. We lift `engines.Render/3D.busy` as the GPU
    // utilization and `power.GPU` as the draw. Intel iGPU has no
    // temperature here (intel_gpu_top doesn't expose one), no serial, no
    // VRAM (shared with system RAM), and no fan: those stay "Not Reported"
    // / empty so the shared QML renderer draws them as N/A without
    // sparklines misreading zeros as real samples.
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(frameJson, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    const QJsonObject obj = doc.object();

    QVariantMap row;
    row["index"] = 0;
    row["name"] = QStringLiteral("Intel iGPU");
    row["temperature"] = QString();
    row["tempCelsius"] = 0.0;
    row["power"] = QString();
    row["memoryTotal"] = QStringLiteral("[N/A]");
    row["memoryTotalMiB"] = 0;
    row["memoryUsed"] = QStringLiteral("[N/A]");
    row["memoryUsedMiB"] = 0;
    row["memoryFree"] = QStringLiteral("[N/A]");
    row["memoryReserved"] = QStringLiteral("[N/A]");
    row["utilMemory"] = QStringLiteral("[N/A]");
    row["utilGpu"] = QStringLiteral("0 %");
    row["utilGpuPct"] = 0.0;
    row["uuid"] = QString();    // set by GpuSource::processIntelJson
    row["serial"] = QStringLiteral("[N/A]");
    row["fan"] = QString();
    row["fanPct"] = -1;
    row["pci"] = QStringLiteral("[N/A]");

    // GPU utilization from engines.Render/3D.busy. Intel also exposes
    // Blitter/Video/VideoEnhance engines, but Render/3D is the one that
    // tells you "is the iGPU busy with graphics". Could take the max of
    // all four in the future; left as the simple read for now.
    const QJsonObject engines = obj.value("engines").toObject();
    const QJsonObject render = engines.value("Render/3D").toObject();
    if (render.contains("busy")) {
        const double pct = render.value("busy").toDouble();
        row["utilGpuPct"] = pct;
        row["utilGpu"] = QString("%1 %").arg(QString::number(pct, 'f', 0));
    }

    // Power draw from power.GPU (the iGPU's share of the package). Keep
    // power.Package out: it includes CPU cores too and would mislead.
    const QJsonObject power = obj.value("power").toObject();
    if (power.contains("GPU")) {
        const double watts = power.value("GPU").toDouble();
        row["power"] = QString("%1 W").arg(QString::number(watts, 'f', 2));
    }

    // Frequency is interesting diagnostically; stash it but don't surface
    // in the default columns yet. The schema has room for future UI.
    const QJsonObject freq = obj.value("frequency").toObject();
    if (freq.contains("actual"))
        row["freqMhz"] = freq.value("actual").toDouble();

    return {row};
}

QVariantList Backend::parseComputeApps(const QString &csv) {
    // Expected schema: gpu_uuid, pid, process_name, used_memory_mib
    // nvidia-smi with no running GPU processes prints just the header and
    // an empty body; both cases yield an empty list here.
    QVariantList rows;
    const QStringList lines = csv.split('\n', Qt::SkipEmptyParts);
    for (int i = 1; i < lines.size(); ++i) {
        const QStringList fields = lines[i].split(',');
        if (fields.size() < 4)
            continue;
        QVariantMap row;
        row["uuid"] = fields[0].trimmed();
        row["pid"] = fields[1].trimmed();
        row["name"] = fields[2].trimmed();
        row["memoryUsed"] = fields[3].trimmed();  // keeps the "123 MiB" string
        rows.append(row);
    }
    return rows;
}

namespace {
// Scan /sys/class/drm for GPU vendors we can talk to on the local box. Fast,
// no subprocess spawn, works even without the vendor's CLI installed (so we
// can still show a "needs intel-gpu-tools" error later if it's missing).
// Returns the vendor hex ids found: 0x10de=NVIDIA, 0x1002=AMD, 0x8086=Intel.
QSet<QString> drmVendorIds() {
    QSet<QString> ids;
    const QDir drm("/sys/class/drm");
    const QStringList entries = drm.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &e : entries) {
        if (!e.startsWith("card") || e.contains('-'))
            continue;  // skip renderD*, connector sub-entries
        QFile f("/sys/class/drm/" + e + "/device/vendor");
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QString v = QString::fromUtf8(f.readLine()).trimmed().toLower();
        if (!v.isEmpty()) ids.insert(v);
    }
    return ids;
}

bool haveCmd(const QString &program) {
    return !QStandardPaths::findExecutable(program).isEmpty();
}
}  // namespace

QList<GpuSource::Vendor> Backend::detectLocalVendors() {
    const QSet<QString> ids = drmVendorIds();
    QList<GpuSource::Vendor> out;
    // NVIDIA: PCI id 0x10de AND nvidia-smi present. Keep nvidia-smi as the
    // gatekeeper so a missing driver doesn't surface as a broken card.
    if (ids.contains("0x10de") && haveCmd("nvidia-smi"))
        out.append(GpuSource::VendorNvidia);
    // Intel: iGPU + the i915 kernel driver's perf counters tool. The tool
    // needs CAP_PERFMON — we discover that at stream time, not here.
    if (ids.contains("0x8086") && haveCmd("intel_gpu_top"))
        out.append(GpuSource::VendorIntel);
    // AMD: amdgpu-driven card + rocm-smi from ROCm. Hosts with only the
    // open-source amdgpu kernel driver and no ROCm userspace won't show up
    // here — that's deliberate, since rocm-smi is the only driverless way
    // to read these metrics at the moment. radeontop would need its own
    // parser; left for a later version.
    if (ids.contains("0x1002") && haveCmd("rocm-smi"))
        out.append(GpuSource::VendorAmd);
    // Escape hatches for hosts where autodetect fails (unusual DRM wiring,
    // vendor-locked kernels, docker containers without /sys bind-mounted):
    // GPUWATCH_FORCE_VENDORS=nvidia,intel,amd forces specific sources on
    // regardless of what /sys/class/drm reports. Also used for development
    // on boxes that don't have the real hardware.
    const QByteArray forced = qgetenv("GPUWATCH_FORCE_VENDORS");
    if (!forced.isEmpty()) {
        for (const QByteArray &v : forced.toLower().split(',')) {
            const QByteArray t = v.trimmed();
            if (t == "nvidia" && !out.contains(GpuSource::VendorNvidia))
                out.append(GpuSource::VendorNvidia);
            else if (t == "intel" && !out.contains(GpuSource::VendorIntel))
                out.append(GpuSource::VendorIntel);
            else if (t == "amd" && !out.contains(GpuSource::VendorAmd))
                out.append(GpuSource::VendorAmd);
        }
    }
    return out;
}

Backend::Backend(QObject *parent) : QObject(parent) {
    // One local source per vendor the box actually has. If none are
    // detected we still add a NVIDIA source — the user may be on a box
    // where nvidia-smi arrives through a PATH update after launch, and
    // the source's "offline" state tells the UI to say so.
    QList<GpuSource::Vendor> vendors = detectLocalVendors();
    if (vendors.isEmpty())
        vendors.append(GpuSource::VendorNvidia);
    for (GpuSource::Vendor v : vendors) {
        auto *src = new GpuSource(this);
        src->setDisplayName(tr("local"));
        src->configureLocal(v, v == GpuSource::VendorNvidia ? defaultQueryArgs()
                                                             : QStringList{});
        connectSource(src);
        m_sources.append(src);
    }

    loadConfig();
}

void Backend::connectSource(GpuSource *src) {
    connect(src, &GpuSource::rowsChanged, this, [this]() {
        aggregate();
        applyAlerts();
        emit gpusChanged();
        m_lastUpdated = QLocale().toString(QDateTime::currentDateTime().time(), QLocale::LongFormat);
        emit lastUpdatedChanged();
        if (!m_error.isEmpty()) {
            m_error.clear();
            emit errorChanged();
        }
    });
    connect(src, &GpuSource::statusChanged, this, [this]() {
        emit hostsChanged();
        // Offline → keep the last-known rows but flag their hostStatus so the
        // UI can gray the group out. applyAlerts has to run after aggregate
        // too, or a status flip after a rowsChanged would erase tempAlert /
        // threshold on the merged rows.
        aggregate();
        applyAlerts();
        emit gpusChanged();
    });
}

GpuSource *Backend::localSource() const {
    return m_sources.isEmpty() ? nullptr : m_sources.first();
}

void Backend::setCommand(const QString &program, const QStringList &args) {
    // Tests drive the local source directly with a fake binary.
    if (auto *src = localSource())
        src->setCommand(program, args);
}

void Backend::setConfigPath(const QString &path) {
    m_configPath = path;
    m_thresholds.clear();
    // Tear down any SSH sources that came from the previous config, then
    // reload. Local sources (one per detected vendor) stay.
    for (int i = m_sources.size() - 1; i >= 0; --i) {
        if (!m_sources[i]->isLocal())
            delete m_sources.takeAt(i);
    }
    loadConfig();
    emit hostsChanged();
}

void Backend::setPaused(bool paused) {
    if (paused == m_paused)
        return;
    m_paused = paused;
    for (auto *src : std::as_const(m_sources)) {
        if (paused)
            src->stop();
        else
            src->start();
    }
    emit pausedChanged();
}

void Backend::start() {
    m_started = true;
    for (auto *src : std::as_const(m_sources))
        src->start();
}

void Backend::primaryAction() { setPaused(!m_paused); }

void Backend::refreshNow() {
    for (auto *src : std::as_const(m_sources))
        src->refreshNow();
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
        row["tempCelsius"] = num(f(2));
        rows.append(row);
    }
    return rows;
}

void Backend::aggregate() {
    m_gpus.clear();
    for (auto *src : std::as_const(m_sources)) {
        const auto status = src->status();
        const QString statusStr = status == GpuSource::Ok       ? "ok"
                                  : status == GpuSource::Polling ? "polling"
                                  : status == GpuSource::Offline ? "offline"
                                                                 : "pending";
        for (const QVariant &v : src->rows()) {
            QVariantMap row = v.toMap();
            // The source stamped host and hostId in onFinished; add status
            // and reachability so the section delegate can render a header.
            row["hostStatus"] = statusStr;
            row["hostLastSeenMs"] = src->lastUpdatedMs();

            // Append this sample to the rolling history and attach the
            // sparkline series — only when the source is live, so an
            // offline host's last-known row doesn't bleed into the chart.
            if (status == GpuSource::Ok) {
                const QString uuid = row.value("uuid").toString();
                if (!uuid.isEmpty()) {
                    History &h = m_history[uuid];
                    // Skip the temp sample when the vendor doesn't report one
                    // (Intel iGPU). An empty history keeps the Sparkline from
                    // drawing a flat line at zero.
                    const double t = row.value("tempCelsius").toDouble();
                    if (t > 0.0) h.temps.append(t);
                    h.utils.append(row.value("utilGpuPct").toDouble());
                    // power.draw comes as "123.45 W" — strip to double.
                    const QString pStr = row.value("power").toString();
                    h.powers.append(pStr.split(' ').value(0).toDouble());
                    while (h.temps.size() > kHistorySize) h.temps.removeFirst();
                    while (h.utils.size() > kHistorySize) h.utils.removeFirst();
                    while (h.powers.size() > kHistorySize) h.powers.removeFirst();
                }
            }
            const QString uuid = row.value("uuid").toString();
            const History &h = m_history.value(uuid);
            QVariantList tempHist, utilHist, powerHist;
            for (double t : h.temps)  tempHist.append(t);
            for (double u : h.utils)  utilHist.append(u);
            for (double p : h.powers) powerHist.append(p);
            row["tempHistory"]  = tempHist;
            row["utilHistory"]  = utilHist;
            row["powerHistory"] = powerHist;

            m_gpus.append(row);
        }
    }
}

void Backend::applyAlerts() {
    QSet<QString> nowAlerting;
    for (int i = 0; i < m_gpus.size(); ++i) {
        QVariantMap row = m_gpus[i].toMap();
        const QString uuid = row.value("uuid").toString();
        const double temp = row.value("tempCelsius").toDouble();
        const double threshold = thresholdFor(uuid);
        const bool wasAlerting = m_alertingUuids.contains(uuid);
        // An offline host can't be trusted to clear an alert (we're looking at
        // stale rows); leave the existing alert state alone for its GPUs.
        const bool stale = row.value("hostStatus").toString() == "offline";
        bool alerting;
        if (stale) {
            alerting = wasAlerting;
        } else if (wasAlerting) {
            alerting = temp > (threshold - kHysteresis);
        } else {
            alerting = temp > threshold;
        }
        row["tempAlert"] = alerting;
        row["threshold"] = threshold;
        m_gpus[i] = row;
        if (alerting)
            nowAlerting.insert(uuid);
    }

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
        return;
    m_thresholds.insert(uuid, v);
    emit thresholdsChanged();
    saveConfig();
    if (!m_gpus.isEmpty()) {
        applyAlerts();
        emit gpusChanged();
    }
}

QVariantList Backend::hosts() const {
    QVariantList out;
    for (auto *src : m_sources) {
        QVariantMap h;
        h["id"] = src->id();
        h["kind"] = src->isLocal() ? "local" : "ssh";
        h["alias"] = src->sshAlias();
        h["displayName"] = src->displayName();
        const auto s = src->status();
        h["status"] = s == GpuSource::Ok       ? "ok"
                      : s == GpuSource::Polling ? "polling"
                      : s == GpuSource::Offline ? "offline"
                                                : "pending";
        h["lastSeenMs"] = src->lastUpdatedMs();
        h["error"] = src->lastError();
        out.append(h);
    }
    return out;
}

GpuSource *Backend::addSshSource(const QString &alias, const QString &displayName) {
    auto *src = new GpuSource(this);
    src->setId("ssh:" + alias);
    src->setDisplayName(displayName.isEmpty() ? alias : displayName);
    // SSH remote hosts stay NVIDIA-only in v0.13.0. Per-vendor remote
    // probing lands when the config gains an explicit `vendors` array.
    src->configureSsh(GpuSource::VendorNvidia, alias, defaultQueryArgs());
    connectSource(src);
    m_sources.append(src);
    return src;
}

void Backend::addHost(const QString &alias, const QString &displayName) {
    const QString a = alias.trimmed();
    if (a.isEmpty())
        return;
    const QString id = "ssh:" + a;
    // No duplicates — same alias, same source.
    for (auto *s : std::as_const(m_sources))
        if (s->id() == id)
            return;
    auto *src = addSshSource(a, displayName);
    emit hostsChanged();
    saveConfig();
    if (m_started && !m_paused)
        src->start();
}

void Backend::removeHost(const QString &id) {
    // Never remove a local source — only SSH hosts are user-removable.
    for (int i = 0; i < m_sources.size(); ++i) {
        if (m_sources[i]->isLocal())
            continue;
        if (m_sources[i]->id() == id) {
            GpuSource *s = m_sources.takeAt(i);
            s->stop();
            s->deleteLater();
            aggregate();
            applyAlerts();
            emit gpusChanged();
            emit hostsChanged();
            saveConfig();
            return;
        }
    }
}

void Backend::renameHost(const QString &id, const QString &displayName) {
    for (auto *src : std::as_const(m_sources)) {
        if (src->id() == id) {
            src->setDisplayName(displayName.isEmpty() ? src->sshAlias() : displayName);
            emit hostsChanged();
            saveConfig();
            aggregate();  // update host field on each row
            emit gpusChanged();
            return;
        }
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
        const double v = std::clamp(it.value().toDouble(kDefaultThreshold), 30.0, 110.0);
        m_thresholds.insert(it.key(), v);
    }

    const QJsonArray hosts = root.value("hosts").toArray();
    for (const QJsonValue &v : hosts) {
        const QJsonObject h = v.toObject();
        const QString alias = h.value("alias").toString().trimmed();
        if (alias.isEmpty())
            continue;
        const QString id = "ssh:" + alias;
        bool have = false;
        for (auto *s : std::as_const(m_sources))
            if (s->id() == id)
                have = true;
        if (have)
            continue;
        addSshSource(alias, h.value("displayName").toString());
    }
}

void Backend::saveConfig() {
    if (m_configPath.isEmpty())
        return;
    QDir().mkpath(QFileInfo(m_configPath).absolutePath());

    QJsonObject thresholds;
    for (auto it = m_thresholds.constBegin(); it != m_thresholds.constEnd(); ++it)
        thresholds.insert(it.key(), it.value());

    QJsonArray hosts;
    for (GpuSource *src : std::as_const(m_sources)) {
        if (src->isLocal())
            continue;
        QJsonObject h;
        h.insert("alias", src->sshAlias());
        h.insert("displayName", src->displayName());
        hosts.append(h);
    }

    QJsonObject root;
    root.insert("thresholds", thresholds);
    root.insert("hosts", hosts);
    QFile f(m_configPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
}
