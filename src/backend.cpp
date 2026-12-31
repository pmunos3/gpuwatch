#include "backend.h"

#include <cmath>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocale>
#include <QRegularExpression>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QWindow>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>

#include "gpusource.h"

// Forward declarations for the per-axis helpers defined below the
// member functions that use them (aggregate / applyAlerts /
// updateRecommendedGpu). Keeps the definitions next to the threshold
// code they support without reordering the whole file.
static const QStringList &axisNames();
static double defaultForAxis(const QString &axis);
static std::pair<double, double> axisRange(const QString &axis);
static double readAxis(const QVariantMap &row, const QString &axis);

Backend::~Backend() {
    // Detach every source from Backend's slots BEFORE tearing them down.
    // Each ~GpuSource calls QProcess::waitForFinished, which pumps the
    // event loop; a buffered readyRead firing during that pump used to
    // emit rowsChanged → Backend::aggregate(), which walks m_sources
    // while qDeleteAll is partway through it. Observed as a shutdown
    // use-after-free in b550 crash reports (14:14 on 2026-12-13).
    for (auto *src : std::as_const(m_sources))
        src->disconnect(this);
    qDeleteAll(m_sources);
    m_sources.clear();
}

QStringList Backend::defaultQueryArgs() {
    return {
        "--query-gpu=index,name,temperature.gpu,power.draw,power.limit,memory.total,memory.reserved,memory.free,memory.used,utilization.memory,utilization.gpu,uuid,serial,fan.speed,pci.bus_id",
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

QVariantList Backend::parseRocmPids(const QByteArray &frameJson) {
    // rocm-smi --showpids -j emits one object whose top-level keys are
    // the running PIDs (either as bare strings "1234" on newer ROCm, or
    // "PID 1234" on older variants). Each value has a process name and
    // a per-card memory figure. rocm-smi's field names differ across
    // releases; we probe for the most common variants and bail quietly
    // on anything we don't recognize — missing procs beat fabricated
    // ones.
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(frameJson, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    const QJsonObject root = doc.object();

    QVariantList rows;
    for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
        if (!it.value().isObject())
            continue;
        const QJsonObject entry = it.value().toObject();

        // PID: strip an optional "PID " prefix and keep only digits.
        QString pid = it.key();
        if (pid.startsWith("PID ", Qt::CaseInsensitive))
            pid = pid.mid(4);
        bool pidOk = false;
        pid.toInt(&pidOk);
        if (!pidOk)
            continue;  // the "system" / "driver version" siblings fall out here

        QString name = entry.value("Process Name").toString();
        if (name.isEmpty()) name = entry.value("Process name").toString();
        if (name.isEmpty()) name = QStringLiteral("(unknown)");

        // VRAM-used variant names across rocm-smi releases.
        double usedB = rocmNum(entry.value("VRAM Memory Used (B)"));
        if (!std::isfinite(usedB))
            usedB = rocmNum(entry.value("GPU memory used (B)"));
        if (!std::isfinite(usedB))
            usedB = rocmNum(entry.value("vram_used"));

        // Card index: "Card" (string) on some versions, or implicit from
        // a "card0" sub-object key. Default to 0 for single-card hosts.
        int cardIndex = 0;
        if (entry.contains("Card"))
            cardIndex = entry.value("Card").toString().toInt();
        else {
            for (auto sub = entry.constBegin(); sub != entry.constEnd(); ++sub) {
                const QString &k = sub.key();
                if (k.startsWith("card", Qt::CaseInsensitive)) {
                    cardIndex = QStringView{k}.mid(4).toInt();
                    break;
                }
            }
        }

        QVariantMap row;
        row["pid"] = pid;
        row["name"] = name;
        row["memoryUsed"] = std::isfinite(usedB)
            ? QString("%1 MiB").arg(qint64(usedB / (1024.0 * 1024.0)))
            : QStringLiteral("[N/A]");
        row["cardIndex"] = cardIndex;
        row["uuid"] = QString();  // caller stamps once it knows the metrics UUIDs
        rows.append(row);
    }
    return rows;
}

namespace {
// v0.20.0 — JSON value → double for the sysfs frame shape. The emitter
// prints real numbers (unquoted) and `null` for missing sensors, so this
// is cheaper and stricter than rocm-smi's string-wrapped values.
double sysfsNum(const QJsonValue &v) {
    if (v.isDouble()) return v.toDouble();
    return qQNaN();
}
}  // namespace

QVariantList Backend::parseAmdSysfs(const QByteArray &frameJson) {
    // {"gpuwatch_amdgpu_sysfs":{"cards":[ {index,pci,name,…}, … ]}}
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(frameJson, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    const QJsonObject cards = doc.object().value("gpuwatch_amdgpu_sysfs").toObject();
    if (cards.isEmpty()) return {};
    const QJsonArray arr = cards.value("cards").toArray();

    QVariantList rows;
    for (const QJsonValue &cv : arr) {
        if (!cv.isObject()) continue;
        const QJsonObject card = cv.toObject();

        QVariantMap row;
        row["index"] = card.value("index").toInt();

        QString name = card.value("name").toString();
        if (name.isEmpty()) name = QStringLiteral("AMD GPU");
        row["name"] = name;

        const double tempC = sysfsNum(card.value("tempC"));
        if (std::isfinite(tempC)) {
            row["tempCelsius"] = tempC;
            row["temperature"] = QString::number(tempC, 'f', 2);
        } else {
            row["tempCelsius"] = 0.0;
            row["temperature"] = QString();
        }

        const double powerW = sysfsNum(card.value("powerW"));
        row["power"] = std::isfinite(powerW)
            ? QString("%1 W").arg(QString::number(powerW, 'f', 2))
            : QString();

        // VRAM bytes are integers in the emitted JSON; use toVariant()
        // to pick up either Double or (future) String safely.
        const double vramTotal = sysfsNum(card.value("vramTotalB"));
        const double vramUsed = sysfsNum(card.value("vramUsedB"));
        auto bytesToMiB = [](double b) -> QString {
            if (!std::isfinite(b)) return QStringLiteral("[N/A]");
            return QString("%1 MiB").arg(qint64(b / (1024.0 * 1024.0)));
        };
        row["memoryTotal"] = bytesToMiB(vramTotal);
        row["memoryUsed"] = bytesToMiB(vramUsed);
        row["memoryFree"] = std::isfinite(vramTotal) && std::isfinite(vramUsed)
            ? bytesToMiB(vramTotal - vramUsed) : QStringLiteral("[N/A]");
        row["memoryReserved"] = QStringLiteral("[N/A]");
        row["memoryTotalMiB"] = std::isfinite(vramTotal)
            ? qint64(vramTotal / (1024.0 * 1024.0)) : 0;
        row["memoryUsedMiB"] = std::isfinite(vramUsed)
            ? qint64(vramUsed / (1024.0 * 1024.0)) : 0;

        // gpu_busy_percent is the amdgpu kernel driver's utilization
        // sample. It's noisy on some generations but matches what
        // radeontop and amdgpu_top show.
        const double util = sysfsNum(card.value("gpuBusyPct"));
        if (std::isfinite(util)) {
            row["utilGpuPct"] = util;
            row["utilGpu"] = QString("%1 %").arg(QString::number(util, 'f', 0));
        } else {
            row["utilGpuPct"] = 0.0;
            row["utilGpu"] = QStringLiteral("0 %");
        }

        // Memory utilization derived from the VRAM bytes we already have;
        // amdgpu doesn't export a pre-computed percentage the way rocm-smi
        // does.
        if (std::isfinite(vramTotal) && vramTotal > 0 && std::isfinite(vramUsed)) {
            const double memPct = (vramUsed / vramTotal) * 100.0;
            row["utilMemory"] = QString("%1 %").arg(QString::number(memPct, 'f', 0));
        } else {
            row["utilMemory"] = QStringLiteral("[N/A]");
        }

        // Fan: fan1_input is RPM, pwm1 is a 0–pwm1_max byte. Keep both
        // for the GUI (RPM for display, pct for threshold comparison).
        const double fanRpm = sysfsNum(card.value("fanRpm"));
        const double pwmPct = sysfsNum(card.value("pwmPct"));
        row["fanRpm"] = std::isfinite(fanRpm) ? fanRpm : 0.0;
        if (std::isfinite(pwmPct)) {
            row["fanPct"] = int(pwmPct);
            row["fan"] = QString("%1 %").arg(int(pwmPct));
        } else {
            row["fanPct"] = -1;
            row["fan"] = QString();
        }

        // UUID: amdgpu exposes `unique_id` only on datacenter cards.
        // When empty, the GpuSource layer synthesizes one from the
        // source id + card index (same path as Intel iGPU).
        row["uuid"] = card.value("uniqueId").toString();

        row["serial"] = QStringLiteral("[N/A]");
        row["pci"] = card.value("pci").toString().isEmpty()
            ? QStringLiteral("[N/A]")
            : card.value("pci").toString();

        // v0.20.0 — tag for compute schedulers. sysfs-path cards have
        // no ROCm, so a tool like inference-atlas filters them out
        // when picking a target for a workload.
        row["driver"] = card.value("driver").toString();  // "amdgpu"
        row["rocm"] = false;
        row["inference"] = false;
        row["renderNode"] = card.value("renderNode").toString();

        rows.append(row);
    }
    return rows;
}

QVariantList Backend::parseAmdSysfsPids(const QByteArray &frameJson) {
    // {"gpuwatch_amdgpu_sysfs_pids":{"pids":[{pid,name,cardIndex,renderNode}, …]}}
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(frameJson, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    const QJsonObject root = doc.object().value("gpuwatch_amdgpu_sysfs_pids").toObject();
    if (root.isEmpty()) return {};
    const QJsonArray arr = root.value("pids").toArray();

    QVariantList rows;
    for (const QJsonValue &pv : arr) {
        if (!pv.isObject()) continue;
        const QJsonObject p = pv.toObject();
        QVariantMap row;
        row["pid"] = QString::number(p.value("pid").toInt());
        QString name = p.value("name").toString();
        if (name.isEmpty()) name = QStringLiteral("(unknown)");
        row["name"] = name;
        // v0.21.2: the emitter reads drm-total-vram from
        // /proc/<pid>/fdinfo/<fd>, deduped per drm-client-id. 0 KiB is
        // a legitimate reading (compositors holding only GTT buffers),
        // so only fall back to N/A when the key is missing entirely.
        if (p.contains("vramKiB")) {
            const qint64 kib = static_cast<qint64>(p.value("vramKiB").toDouble());
            if (kib >= 1024)
                row["memoryUsed"] = QString("%1 MiB").arg(kib / 1024);
            else
                row["memoryUsed"] = QString("%1 KiB").arg(kib);
        } else {
            row["memoryUsed"] = QStringLiteral("[N/A]");
        }
        row["cardIndex"] = p.value("cardIndex").toInt();
        // v0.22.5: sysfs emitter now echoes the card's uniqueId per pid so
        // GpuSource::emitWithProcs can key procs to the right row. Pre-0.22.5
        // emitters omit the field — the row stays empty and procs still
        // fall through the (less specific) cardIndex path on the Qt side.
        row["uuid"] = p.value("uuid").toString();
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
#ifdef Q_OS_WIN
    // /sys/class/drm is a Linux kernel surface; Windows has no equivalent
    // path. Vendor autodetect on Windows falls back to probing for the
    // vendor CLI (nvidia-smi.exe) in detectLocalVendors() instead.
    return ids;
#else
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
#endif
}

bool haveCmd(const QString &program) {
    return !QStandardPaths::findExecutable(program).isEmpty();
}

// Vendor slug used in source ids and config.json. Must match the slugs
// embedded in configureSsh/configureLocal so round-tripping a saved host
// recreates the same `ssh:<alias>:<slug>` id.
QString vendorSlug(GpuSource::Vendor v) {
    switch (v) {
        case GpuSource::VendorIntel:  return QStringLiteral("intel");
        case GpuSource::VendorAmd:    return QStringLiteral("amd");
        case GpuSource::VendorNvidia: break;
    }
    return QStringLiteral("nvidia");
}
GpuSource::Vendor vendorFromSlug(const QString &s) {
    const QString l = s.trimmed().toLower();
    if (l == "intel") return GpuSource::VendorIntel;
    if (l == "amd")   return GpuSource::VendorAmd;
    return GpuSource::VendorNvidia;
}
}  // namespace

QList<GpuSource::Vendor> Backend::detectLocalVendors() {
    QList<GpuSource::Vendor> out;
#ifdef Q_OS_WIN
    // Windows has no /sys/class/drm to walk. Probe the vendor CLI only —
    // nvidia-smi.exe ships with the NVIDIA driver and is on PATH via
    // C:\Windows\System32. AMD and Intel GPU monitoring on Windows need
    // their own vendor SDKs (NVAPI/ADL/Intel GPU Profiler) rather than
    // rocm-smi / intel_gpu_top, so for v0.21+ Windows ships with NVIDIA
    // monitoring only; AMD/Intel sources stay Linux-only until ported.
    if (haveCmd("nvidia-smi"))
        out.append(GpuSource::VendorNvidia);
    // Honour GPUWATCH_FORCE_VENDORS the same way as Linux below, so tests
    // and dev setups can still pin a vendor list explicitly.
    const QByteArray forcedW = qgetenv("GPUWATCH_FORCE_VENDORS");
    if (!forcedW.isEmpty()) {
        QList<GpuSource::Vendor> forcedOut;
        for (const QByteArray &v : forcedW.toLower().split(',')) {
            const QByteArray t = v.trimmed();
            if (t == "nvidia" && !forcedOut.contains(GpuSource::VendorNvidia))
                forcedOut.append(GpuSource::VendorNvidia);
            // AMD/Intel entries are accepted but then no-op at stream
            // time — the Windows configureLocal() path leaves the source
            // inert for those vendors.
            else if (t == "intel" && !forcedOut.contains(GpuSource::VendorIntel))
                forcedOut.append(GpuSource::VendorIntel);
            else if (t == "amd" && !forcedOut.contains(GpuSource::VendorAmd))
                forcedOut.append(GpuSource::VendorAmd);
        }
        return forcedOut;
    }
    return out;
#else
    const QSet<QString> ids = drmVendorIds();
    // NVIDIA: PCI id 0x10de AND nvidia-smi present. Keep nvidia-smi as the
    // gatekeeper so a missing driver doesn't surface as a broken card.
    if (ids.contains("0x10de") && haveCmd("nvidia-smi"))
        out.append(GpuSource::VendorNvidia);
    // Intel: iGPU + the i915 kernel driver's perf counters tool. The tool
    // needs CAP_PERFMON — we discover that at stream time, not here.
    if (ids.contains("0x8086") && haveCmd("intel_gpu_top"))
        out.append(GpuSource::VendorIntel);
    // AMD: amdgpu-driven card in /sys/class/drm. v0.20.0 moved the AMD
    // source to a two-track emitter (rocm-smi when it covers the card,
    // sysfs/hwmon/DRM otherwise), so rocm-smi is no longer gating:
    // Polaris + Lexa + any other non-ROCm amdgpu card goes through the
    // sysfs path. The emitter script picks its own track at startup.
    if (ids.contains("0x1002"))
        out.append(GpuSource::VendorAmd);
    // Escape hatch for hosts where autodetect is wrong (unusual DRM wiring,
    // vendor-locked kernels, docker containers without /sys bind-mounted),
    // and the lever the test suite pulls to pin a vendor set on a mixed
    // machine. v0.20.2 clarified the semantics: when set, it REPLACES the
    // autodetected list rather than augmenting it, so a machine with a
    // real AMD card can still run a nvidia-only test pass.
    const QByteArray forced = qgetenv("GPUWATCH_FORCE_VENDORS");
    if (!forced.isEmpty()) {
        QList<GpuSource::Vendor> forcedOut;
        for (const QByteArray &v : forced.toLower().split(',')) {
            const QByteArray t = v.trimmed();
            if (t == "nvidia" && !forcedOut.contains(GpuSource::VendorNvidia))
                forcedOut.append(GpuSource::VendorNvidia);
            else if (t == "intel" && !forcedOut.contains(GpuSource::VendorIntel))
                forcedOut.append(GpuSource::VendorIntel);
            else if (t == "amd" && !forcedOut.contains(GpuSource::VendorAmd))
                forcedOut.append(GpuSource::VendorAmd);
        }
        return forcedOut;
    }
    return out;
#endif
}

Backend::Backend(QObject *parent) : QObject(parent) {
    // Timed-mute expiry: single-shot timer re-emits the property change
    // when a muteFor(seconds) deadline passes, so QML and the tray
    // checkbox update without polling.
    m_muteExpiryTimer.setSingleShot(true);
    connect(&m_muteExpiryTimer, &QTimer::timeout, this, [this]() {
        if (m_audibleMuteUntilMs > 0 &&
            QDateTime::currentMSecsSinceEpoch() >= m_audibleMuteUntilMs) {
            m_audibleMuteUntilMs = 0;
            emit audibleAlertsMutedChanged();
        }
    });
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

bool Backend::audibleAlertsMuted() const {
    if (m_audibleAlertsMuted)
        return true;
    if (m_audibleMuteUntilCleared)
        return true;
    if (m_audibleMuteUntilMs > 0 &&
        QDateTime::currentMSecsSinceEpoch() < m_audibleMuteUntilMs)
        return true;
    return false;
}

void Backend::setAudibleAlertsMuted(bool muted) {
    if (muted == m_audibleAlertsMuted)
        return;
    m_audibleAlertsMuted = muted;
    emit audibleAlertsMutedChanged();
    saveConfig();
}

void Backend::muteFor(int seconds) {
    if (seconds <= 0) {
        clearMute();
        return;
    }
    m_audibleMuteUntilMs = QDateTime::currentMSecsSinceEpoch()
                           + qint64(seconds) * 1000;
    // Fire a one-shot timer so audibleAlertsMutedChanged() re-emits the
    // instant the timed mute expires; the UI's checked state and the
    // "N min left" label flip without the user having to click anything.
    m_muteExpiryTimer.start(seconds * 1000);
    emit audibleAlertsMutedChanged();
}

void Backend::muteUntilCleared() {
    // No-op if nothing is actually alerting — otherwise we'd silently
    // mute the next unrelated alert too.
    if (!anyAlerting())
        return;
    m_audibleMuteUntilCleared = true;
    emit audibleAlertsMutedChanged();
}

void Backend::clearMute() {
    const bool wasMuted = audibleAlertsMuted();
    const bool permPrev = m_audibleAlertsMuted;
    m_audibleAlertsMuted = false;
    m_audibleMuteUntilMs = 0;
    m_audibleMuteUntilCleared = false;
    m_muteExpiryTimer.stop();
    if (wasMuted)
        emit audibleAlertsMutedChanged();
    if (permPrev)
        saveConfig();  // permanent toggle flipped — persist it
}

QVariantList Backend::history(const QString &uuid) const {
    // When SQLite history is open, serve from disk — survives
    // process restarts. Fall back to the in-memory ring for the
    // disabled-persistence case (or if the DB open failed).
    if (m_historyDb.isOpen()) {
        QVariantList out;
        QSqlQuery q(m_historyDb);
        // v0.19.8 — cap at the last 300 samples. The history trace
        // Canvas is ~500 px wide; rendering all 86,400 samples from
        // a 24h ring onto 500 pixels wastes ~170× work and is where
        // the "window visible leaks ~5 MB/sec and CPU climbs
        // linearly with uptime" bug came from. Each model-changed
        // tick calls this for every GPU, and at 13h uptime the list
        // was 49k items × 5 QVariantMaps = ~740k QVariant allocations
        // per second across 3 GPUs. 300 samples is 5 min of trace
        // at 1 Hz, enough for the current Canvas resolution. Queries
        // are also now ORDER BY ts DESC LIMIT so SQLite can short-
        // circuit the scan against the (uuid, ts) index.
        q.prepare(QStringLiteral(
            "SELECT ts, temp, util, power, mem_used FROM samples "
            "WHERE uuid = :uuid ORDER BY ts DESC LIMIT 300"));
        q.bindValue(":uuid", uuid);
        if (q.exec()) {
            QVariantList rev;
            while (q.next()) {
                QVariantMap s;
                s["t"]       = q.value(0).toLongLong();
                s["temp"]    = q.value(1).toDouble();
                s["util"]    = q.value(2).toDouble();
                s["power"]   = q.value(3).toDouble();
                s["memUsed"] = q.value(4).toDouble();
                rev.append(s);
            }
            for (int i = rev.size() - 1; i >= 0; --i)
                out.append(rev.at(i));
        }
        return out;
    }
    return m_longHistory.value(uuid);
}

void Backend::appendLongHistory() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool persist = m_historyDb.isOpen();
    QSqlQuery insert(m_historyDb);
    if (persist) {
        insert.prepare(QStringLiteral(
            "INSERT INTO samples(ts, host, uuid, temp, util, mem_used, mem_total, power, fan) "
            "VALUES(:ts, :host, :uuid, :temp, :util, :memUsed, :memTotal, :power, :fan)"));
    }
    for (const QVariant &v : std::as_const(m_gpus)) {
        const QVariantMap r = v.toMap();
        const QString uuid = r.value("uuid").toString();
        if (uuid.isEmpty()) continue;
        const double temp    = r.value("tempCelsius").toDouble();
        const double util    = r.value("utilGpuPct").toDouble();
        // power.draw is stored as "123.45 W" — split off the number.
        const double power   = r.value("power").toString().split(' ').value(0).toDouble();
        const double memUsed = r.value("memoryUsedMiB").toDouble();
        const double memTotal = r.value("memoryTotalMiB").toDouble();
        const double fan     = r.value("fanPct").toDouble();

        QVariantList &ring = m_longHistory[uuid];
        QVariantMap s;
        s["t"]       = now;
        s["temp"]    = temp;
        s["util"]    = util;
        s["power"]   = power;
        s["memUsed"] = memUsed;
        ring.append(s);
        while (ring.size() > kLongHistoryMax)
            ring.removeFirst();

        if (persist) {
            insert.bindValue(":ts",       now);
            insert.bindValue(":host",     r.value("host").toString());
            insert.bindValue(":uuid",     uuid);
            insert.bindValue(":temp",     temp);
            insert.bindValue(":util",     util);
            insert.bindValue(":memUsed",  memUsed);
            insert.bindValue(":memTotal", memTotal);
            insert.bindValue(":power",    power);
            insert.bindValue(":fan",      fan);
            if (!insert.exec()) {
                // v0.19.3 shipped with a silent INSERT failure that
                // left the file growing but the table at 0 rows. Log
                // the first failure so we can diagnose on sight.
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    qWarning("gpuwatch: history insert failed: %s",
                        qPrintable(insert.lastError().text()));
                }
            }
        }
    }

    // Prune once a minute, not every tick — pruning holds a write
    // lock long enough to be worth batching.
    if (persist && now - m_historyLastPruneMs > kHistoryPruneIntervalS * 1000) {
        pruneHistoryDb();
        m_historyLastPruneMs = now;
    }
}

void Backend::openHistoryDb() {
    closeHistoryDb();
    if (m_historyDbPath.isEmpty())
        return;
    // Named connection so a second Backend in the same process (tests
    // open several in sequence) doesn't collide on the default one.
    const QString conn = QStringLiteral("gpuwatch-history-%1")
                             .arg(reinterpret_cast<quintptr>(this));
    m_historyDb = QSqlDatabase::addDatabase("QSQLITE", conn);
    QDir().mkpath(QFileInfo(m_historyDbPath).absolutePath());
    m_historyDb.setDatabaseName(m_historyDbPath);
    if (!m_historyDb.open()) {
        m_historyDb = QSqlDatabase();
        QSqlDatabase::removeDatabase(conn);
        return;
    }
    QSqlQuery q(m_historyDb);
    // WAL for concurrent readers (another process grafana-style
    // scraping the file while we write).
    q.exec("PRAGMA journal_mode=WAL");
    q.exec("PRAGMA synchronous=NORMAL");
    q.exec(
        "CREATE TABLE IF NOT EXISTS samples("
        "ts INTEGER NOT NULL, host TEXT NOT NULL, uuid TEXT NOT NULL, "
        "temp REAL, util REAL, mem_used REAL, mem_total REAL, "
        "power REAL, fan REAL)");
    q.exec("CREATE INDEX IF NOT EXISTS samples_uuid_ts ON samples(uuid, ts)");
    pruneHistoryDb();
    m_historyLastPruneMs = QDateTime::currentMSecsSinceEpoch();
}

void Backend::closeHistoryDb() {
    if (!m_historyDb.isValid())
        return;
    const QString conn = m_historyDb.connectionName();
    m_historyDb.close();
    m_historyDb = QSqlDatabase();
    QSqlDatabase::removeDatabase(conn);
}

void Backend::pruneHistoryDb() {
    if (!m_historyDb.isOpen()) return;
    QSqlQuery q(m_historyDb);
    const qint64 cutoff = QDateTime::currentMSecsSinceEpoch() - kHistoryRetentionS * 1000;
    q.prepare(QStringLiteral("DELETE FROM samples WHERE ts < :cutoff"));
    q.bindValue(":cutoff", cutoff);
    q.exec();
}

void Backend::setHistoryDb(const QString &path) {
    m_historyDbPath = path;
    openHistoryDb();
}

void Backend::setPrometheusToken(const QString &token) {
    if (m_prometheusToken == token) return;
    m_prometheusToken = token;
    saveConfig();
}

void Backend::setStartMinimized(bool v) {
    if (m_startMinimized == v) return;
    m_startMinimized = v;
    saveConfig();
    emit startMinimizedChanged();
}

// #14 — per-GPU display-name and color overrides. Values live in
// config.json under "gpuOverrides": {uuid: {displayName, color}} and
// are stamped onto each row in aggregate(). Either empty clears the
// override; resetGpuOverride clears both.
void Backend::setGpuDisplayName(const QString &uuid, const QString &name) {
    if (uuid.isEmpty()) return;
    QVariantMap entry = m_gpuOverrides.value(uuid);
    if (name.trimmed().isEmpty())
        entry.remove("displayName");
    else
        entry.insert("displayName", name.trimmed());
    if (entry.isEmpty())
        m_gpuOverrides.remove(uuid);
    else
        m_gpuOverrides.insert(uuid, entry);
    saveConfig();
    if (!m_gpus.isEmpty()) {
        aggregate();
        applyAlerts();
        emit gpusChanged();
    }
}

void Backend::setGpuColor(const QString &uuid, const QString &hex) {
    if (uuid.isEmpty()) return;
    QVariantMap entry = m_gpuOverrides.value(uuid);
    const QString h = hex.trimmed();
    // Accept "#rrggbb" or blank only; reject malformed strings so a
    // stray edit doesn't poison the config.
    static const QRegularExpression re(R"(^#[0-9a-fA-F]{6}$)");
    if (h.isEmpty())
        entry.remove("color");
    else if (re.match(h).hasMatch())
        entry.insert("color", h);
    else
        return;
    if (entry.isEmpty())
        m_gpuOverrides.remove(uuid);
    else
        m_gpuOverrides.insert(uuid, entry);
    saveConfig();
    if (!m_gpus.isEmpty()) {
        aggregate();
        applyAlerts();
        emit gpusChanged();
    }
}

void Backend::resetGpuOverride(const QString &uuid) {
    if (!m_gpuOverrides.contains(uuid)) return;
    m_gpuOverrides.remove(uuid);
    saveConfig();
    if (!m_gpus.isEmpty()) {
        aggregate();
        applyAlerts();
        emit gpusChanged();
    }
}

QString Backend::gpuDisplayName(const QString &uuid) const {
    return m_gpuOverrides.value(uuid).value("displayName").toString();
}

QString Backend::gpuColor(const QString &uuid) const {
    return m_gpuOverrides.value(uuid).value("color").toString();
}

QString Backend::openLog(const QString &path) {
    if (m_logFile.isOpen())
        m_logFile.close();
    if (path.isEmpty())
        return {};
    m_logIsJson = path.endsWith(".jsonl", Qt::CaseInsensitive)
               || path.endsWith(".json",  Qt::CaseInsensitive);
    const bool fresh = !QFileInfo::exists(path);
    m_logFile.setFileName(path);
    if (!m_logFile.open(QIODevice::Append | QIODevice::Text))
        return m_logFile.errorString();
    if (fresh && !m_logIsJson) {
        m_logFile.write("timestamp,host,uuid,name,temp_c,util_percent,"
                        "mem_used_mib,mem_total_mib,power_w,fan_percent,"
                        "status,threshold_c\n");
        m_logFile.flush();
    }
    return {};
}

int Backend::muteSecondsRemaining() const {
    if (m_audibleMuteUntilMs <= 0) return 0;
    const qint64 remain = m_audibleMuteUntilMs
                          - QDateTime::currentMSecsSinceEpoch();
    return remain > 0 ? int(remain / 1000) : 0;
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
        // v0.19.1 adds power.limit at column 4; fall back to the
        // pre-0.19.1 layout (no power.limit column) when fewer
        // columns come back, so an older fake-smi test or a vendor
        // override still parses.
        const bool hasPowerLimit = fields.size() >= 15;
        if (fields.size() < 10)
            continue;
        QVariantMap row;
        const auto f = [&](int k) { return fields[k].trimmed(); };
        row["index"] = f(0);
        row["name"] = f(1);
        row["temperature"] = f(2);
        row["power"] = f(3);
        int c = hasPowerLimit ? 4 : 3;   // power.limit column, or reuse power.draw's
        if (hasPowerLimit)
            row["powerLimit"] = f(4);
        else
            row["powerLimit"] = QString();  // vendor didn't report it
        row["memoryTotal"] = f(c + 1);
        row["memoryReserved"] = f(c + 2);
        row["memoryFree"] = f(c + 3);
        row["memoryUsed"] = f(c + 4);
        row["utilMemory"] = f(c + 5);
        row["utilGpu"] = f(c + 6);
        row["uuid"] = fields.size() > c + 7 ? f(c + 7) : QString();
        row["serial"] = fields.size() > c + 8 ? f(c + 8) : QString();
        row["fan"] = fields.size() > c + 9 ? f(c + 9) : QString();
        row["pci"] = fields.size() > c + 10 ? f(c + 10) : QString();
        row["memoryUsedMiB"] = num(f(c + 4));
        row["memoryTotalMiB"] = num(f(c + 1));
        row["utilGpuPct"] = num(f(c + 6));
        row["fanPct"] = (fields.size() > c + 9 && f(c + 9) != "[N/A]") ? num(f(c + 9)) : -1.0;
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

            // #14 — stamp any per-UUID display-name / color overrides
            // onto the row. Original vendor-reported name stays in
            // "name" so the About dialog, log output, and the
            // compute-apps list still read the hardware model.
            const QString uuidKey = row.value("uuid").toString();
            if (m_gpuOverrides.contains(uuidKey)) {
                const QVariantMap ov = m_gpuOverrides.value(uuidKey);
                const QString dn = ov.value("displayName").toString();
                if (!dn.isEmpty()) row["displayName"] = dn;
                const QString c = ov.value("color").toString();
                if (!c.isEmpty())  row["displayColor"] = c;
            }
            m_gpus.append(row);
        }
    }
    updateRecommendedGpu();
}

void Backend::updateRecommendedGpu() {
    // Pick the GPU with the most headroom for a new workload. Scoring
    // is deliberately simple: more free VRAM, lower utilisation,
    // lower temperature and lower fan each contribute. Offline hosts
    // and GPUs below the "live data" bar are skipped — we don't want
    // to recommend a card we can't see.
    //
    // The weights roughly mirror what a human picks by eye: VRAM-free
    // matters most (a loaded card will OOM before anything else),
    // then util, then thermal + fan headroom as tiebreakers.
    double best = -1.0;
    QString bestUuid;
    for (const QVariant &v : std::as_const(m_gpus)) {
        const QVariantMap r = v.toMap();
        if (r.value("hostStatus").toString() == "offline") continue;
        const double memUsed  = r.value("memoryUsedMiB").toDouble();
        const double memTotal = r.value("memoryTotalMiB").toDouble();
        if (memTotal <= 0.0) continue;  // Intel iGPU often reports no total
        const double vramFreePct = 100.0 * (1.0 - std::clamp(memUsed / memTotal, 0.0, 1.0));
        const double utilFreePct = 100.0 - std::clamp(r.value("utilGpuPct").toDouble(), 0.0, 100.0);
        const double tempC = r.value("tempCelsius").toDouble();
        // Headroom from 90 °C, normalised to 0..100. 60 °C → 50 pts;
        // 85 °C → ~6 pts; above 90 → 0.
        const double tempHead = std::clamp((90.0 - tempC) / 60.0 * 100.0, 0.0, 100.0);
        const double fanFreePct = 100.0 - std::clamp(r.value("fanPct").toDouble(), 0.0, 100.0);
        const double score = 0.45 * vramFreePct
                           + 0.30 * utilFreePct
                           + 0.15 * tempHead
                           + 0.10 * fanFreePct;
        if (score > best) {
            best = score;
            bestUuid = r.value("uuid").toString();
        }
    }
    // Stamp the badge on the winning row so QML binds don't need a
    // second lookup by UUID.
    for (int i = 0; i < m_gpus.size(); ++i) {
        QVariantMap r = m_gpus[i].toMap();
        r["recommended"] = (r.value("uuid").toString() == bestUuid && !bestUuid.isEmpty());
        m_gpus[i] = r;
    }
    if (bestUuid != m_recommendedUuid) {
        m_recommendedUuid = bestUuid;
        emit recommendedGpuChanged();
    }
}

void Backend::applyAlerts() {
    QSet<QString> nowAlerting;
    QSet<QString> nowAlertingAxis;   // "<uuid>|<axis>" pairs
    // For the legacy per-uuid `alertTriggered(…, celsius, threshold)`
    // signal we need the temperature reading + its threshold for the
    // cards that fired. Collect once, emit in the diff pass below.
    QHash<QString, double> tempAtUuid, tempThresholdAtUuid;

    for (int i = 0; i < m_gpus.size(); ++i) {
        QVariantMap row = m_gpus[i].toMap();
        const QString uuid = row.value("uuid").toString();
        // An offline host can't be trusted to clear an alert (we're looking at
        // stale rows); carry the existing alert state through for its GPUs.
        const bool stale = row.value("hostStatus").toString() == "offline";
        const bool uuidWasAlerting = m_alertingUuids.contains(uuid);
        bool uuidNow = false;
        QVariantMap perAxisAlert;      // axis → bool, for QML
        QVariantMap perAxisThreshold;  // axis → threshold, for QML tooltips
        for (const QString &axis : axisNames()) {
            const double value = readAxis(row, axis);
            // Axes the vendor doesn't fill report 0 — skip those so an
            // Intel iGPU doesn't scream "fan 0% < 90%". The temp axis
            // follows the same convention (0 = N/A for Intel).
            if (value <= 0.0) {
                perAxisAlert.insert(axis, false);
                perAxisThreshold.insert(axis, thresholdAxis(uuid, axis));
                continue;
            }
            const double threshold = thresholdAxis(uuid, axis);
            const QString axisKey = uuid + '|' + axis;
            const bool wasAlerting = m_alertingAxisKeys.contains(axisKey);
            bool alerting;
            if (stale) {
                alerting = wasAlerting;
            } else if (wasAlerting) {
                alerting = value > (threshold - kHysteresis);
            } else {
                alerting = value > threshold;
            }
            perAxisAlert.insert(axis, alerting);
            perAxisThreshold.insert(axis, threshold);
            if (alerting) {
                nowAlertingAxis.insert(axisKey);
                uuidNow = true;
            }
        }
        row["alertAxes"]      = perAxisAlert;       // {axis: bool}
        row["thresholdAxes"]  = perAxisThreshold;   // {axis: value}
        // Legacy fields — temperature only, so the on-card red border
        // code and existing tests keep working. QML can switch to
        // alertAxes.temp at its leisure.
        row["tempAlert"]      = perAxisAlert.value("temp").toBool();
        row["threshold"]      = perAxisThreshold.value("temp").toDouble();
        // "Any axis alerting" — set for every alerting axis the card has.
        row["anyAxisAlert"]   = uuidNow;
        // Human-readable list for tooltips: "temp, fan"
        QStringList firing;
        for (const QString &a : axisNames())
            if (perAxisAlert.value(a).toBool()) firing.append(a);
        row["alertingAxes"]   = firing;
        m_gpus[i] = row;
        if (uuidNow) {
            nowAlerting.insert(uuid);
            tempAtUuid[uuid]           = row.value("tempCelsius").toDouble();
            tempThresholdAtUuid[uuid]  = perAxisThreshold.value("temp").toDouble();
        }
        Q_UNUSED(uuidWasAlerting);
    }

    // Diff per-axis alert state and emit the granular signals.
    for (const QString &key : nowAlertingAxis) {
        if (!m_alertingAxisKeys.contains(key)) {
            const int sep = key.indexOf('|');
            const QString uuid = key.left(sep);
            const QString axis = key.mid(sep + 1);
            // Find the name + value for the signal payload.
            QString name;
            double value = 0.0;
            for (const QVariant &v : std::as_const(m_gpus)) {
                const QVariantMap r = v.toMap();
                if (r.value("uuid").toString() == uuid) {
                    name = r.value("name").toString();
                    value = readAxis(r, axis);
                    break;
                }
            }
            emit alertTriggeredAxis(uuid, name, axis, value, thresholdAxis(uuid, axis));
        }
    }
    for (const QString &key : m_alertingAxisKeys) {
        if (!nowAlertingAxis.contains(key)) {
            const int sep = key.indexOf('|');
            const QString uuid = key.left(sep);
            const QString axis = key.mid(sep + 1);
            QString name;
            for (const QVariant &v : std::as_const(m_gpus)) {
                const QVariantMap r = v.toMap();
                if (r.value("uuid").toString() == uuid) {
                    name = r.value("name").toString();
                    break;
                }
            }
            emit alertClearedAxis(uuid, name, axis);
        }
    }
    m_alertingAxisKeys = nowAlertingAxis;

    // Legacy per-uuid signals — emit for uuids that crossed the
    // uuid-level threshold (ANY axis alerting). Tests + sound + tray
    // continue to listen here.
    const QSet<QString> previous = m_alertingUuids;
    const bool wasAny = !previous.isEmpty();
    for (const QVariant &v : std::as_const(m_gpus)) {
        const QVariantMap row = v.toMap();
        const QString uuid = row.value("uuid").toString();
        const QString name = row.value("name").toString();
        const bool now = nowAlerting.contains(uuid);
        const bool before = previous.contains(uuid);
        if (now && !before) {
            emit alertTriggered(uuid, name,
                                tempAtUuid.value(uuid),
                                tempThresholdAtUuid.value(uuid));
        } else if (!now && before) {
            emit alertCleared(uuid, name);
        }
    }
    m_alertingUuids = nowAlerting;
    if (wasAny != !nowAlerting.isEmpty())
        emit alertStateChanged();

    // "Mute until next clear" releases the moment the cards all drop
    // back below their thresholds. The permanent and timed mutes are
    // independent and stay in effect.
    if (m_audibleMuteUntilCleared && nowAlerting.isEmpty()) {
        m_audibleMuteUntilCleared = false;
        emit audibleAlertsMutedChanged();
    }

    // Record one sample per GPU in the long-history ring now that
    // rows are finalized (threshold + alert state present).
    appendLongHistory();

    // Append a row per GPU to the log file if one is open. Called from
    // the end of applyAlerts because by now each m_gpus row has its
    // tempAlert/threshold stamped and the aggregate is settled.
    if (!m_logFile.isOpen()) return;
    const QString ts = QDateTime::currentDateTimeUtc()
                        .toString(Qt::ISODateWithMs);
    for (const QVariant &v : std::as_const(m_gpus)) {
        const QVariantMap r = v.toMap();
        if (m_logIsJson) {
            QJsonObject o;
            o["timestamp"] = ts;
            o["host"]      = r.value("host").toString();
            o["uuid"]      = r.value("uuid").toString();
            o["name"]      = r.value("name").toString();
            o["temp_c"]    = r.value("tempCelsius").toDouble();
            o["util_percent"]  = r.value("utilGpuPct").toDouble();
            o["mem_used_mib"]  = r.value("memoryUsedMiB").toDouble();
            o["mem_total_mib"] = r.value("memoryTotalMiB").toDouble();
            o["power_w"]       = r.value("power").toString().split(' ').value(0).toDouble();
            o["fan_percent"]   = r.value("fanPct").toDouble();
            o["status"]        = r.value("hostStatus").toString();
            o["threshold_c"]   = r.value("threshold").toDouble();
            m_logFile.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
            m_logFile.write("\n");
        } else {
            auto csv = [](const QString &s) {
                QString e = s; e.replace('"', "\"\"");
                return QString("\"%1\"").arg(e);
            };
            m_logFile.write(QString("%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12\n")
                .arg(ts,
                     csv(r.value("host").toString()),
                     csv(r.value("uuid").toString()),
                     csv(r.value("name").toString()))
                .arg(r.value("tempCelsius").toDouble())
                .arg(r.value("utilGpuPct").toDouble())
                .arg(r.value("memoryUsedMiB").toDouble())
                .arg(r.value("memoryTotalMiB").toDouble())
                .arg(r.value("power").toString().split(' ').value(0).toDouble())
                .arg(r.value("fanPct").toDouble())
                .arg(r.value("hostStatus").toString())
                .arg(r.value("threshold").toDouble())
                .toUtf8());
        }
    }
    m_logFile.flush();
}

// Canonical axis slugs used by threshold storage, setThresholdAxis/
// thresholdAxis, applyAlerts and the per-axis alert signals. Keep
// this and defaultForAxis()/axisRange() in sync when adding axes.
static const QStringList &axisNames() {
    static const QStringList names{"temp", "fanPct", "powerPct", "utilPct"};
    return names;
}

static double defaultForAxis(const QString &axis) {
    if (axis == "temp")     return Backend::kDefaultTempC;
    if (axis == "fanPct")   return Backend::kDefaultFanPct;
    if (axis == "powerPct") return Backend::kDefaultPowerPct;
    if (axis == "utilPct")  return Backend::kDefaultUtilPct;
    return 0.0;
}

static std::pair<double, double> axisRange(const QString &axis) {
    // temp: 30..110 °C (same as the old clamp). Everything else is a
    // percentage: 0..100.
    if (axis == "temp") return {30.0, 110.0};
    return {0.0, 100.0};
}

// Current reading for an axis from a gpu row. Centralised so both
// applyAlerts and updateRecommendedGpu read the same thing.
static double readAxis(const QVariantMap &row, const QString &axis) {
    if (axis == "temp")     return row.value("tempCelsius").toDouble();
    if (axis == "fanPct")   return row.value("fanPct").toDouble();
    if (axis == "utilPct")  return row.value("utilGpuPct").toDouble();
    if (axis == "powerPct") {
        // Convert "123.45 W" + "170 W" cap into % of TDP. When the
        // vendor doesn't report a cap (Intel iGPU, a card queried
        // without --query-gpu=power.limit, or any backend that leaves
        // powerLimit empty), return 0 so applyAlerts treats this axis
        // as "no data" and skips it. Mixing raw watts into a percent
        // threshold was a v0.18.0 false-alert source.
        const double watts = row.value("power").toString().split(' ').value(0).toDouble();
        const double cap   = row.value("powerLimit").toString().split(' ').value(0).toDouble();
        return (cap > 0.0) ? (watts / cap) * 100.0 : 0.0;
    }
    return 0.0;
}

double Backend::thresholdFor(const QString &uuid) const {
    return thresholdAxis(uuid, QStringLiteral("temp"));
}

double Backend::thresholdAxis(const QString &uuid, const QString &axis) const {
    const auto it = m_thresholds.constFind(uuid);
    if (it == m_thresholds.constEnd())
        return defaultForAxis(axis);
    const auto ax = it->constFind(axis);
    return ax == it->constEnd() ? defaultForAxis(axis) : *ax;
}

QVariantMap Backend::thresholdsMap() const {
    // Legacy map: temperature-only, {uuid: tempC}. Kept so the existing
    // QML threshold dialog + tests keep working during the transition.
    QVariantMap m;
    for (auto it = m_thresholds.constBegin(); it != m_thresholds.constEnd(); ++it) {
        const auto t = it->constFind(QStringLiteral("temp"));
        if (t != it->constEnd())
            m.insert(it.key(), *t);
    }
    return m;
}

QVariantMap Backend::thresholdsAll() const {
    // Nested map {uuid: {axis: value}}. Missing axes fall back to
    // defaults; QML can look them up individually via thresholdAxis.
    QVariantMap out;
    for (auto it = m_thresholds.constBegin(); it != m_thresholds.constEnd(); ++it) {
        QVariantMap inner;
        for (auto ax = it->constBegin(); ax != it->constEnd(); ++ax)
            inner.insert(ax.key(), ax.value());
        out.insert(it.key(), inner);
    }
    return out;
}

QVariantMap Backend::defaultThresholds() const {
    QVariantMap m;
    for (const QString &a : axisNames())
        m.insert(a, defaultForAxis(a));
    return m;
}

void Backend::setThreshold(const QString &uuid, double celsius) {
    setThresholdAxis(uuid, QStringLiteral("temp"), celsius);
}

void Backend::setThresholdAxis(const QString &uuid, const QString &axis, double value) {
    if (uuid.isEmpty())
        return;
    if (!axisNames().contains(axis))
        return;
    const auto [lo, hi] = axisRange(axis);
    const double v = std::clamp(value, lo, hi);
    // Landing exactly on the default removes the override — keeps the
    // persisted config small and portable across identical-model cards.
    QHash<QString, double> &axes = m_thresholds[uuid];
    const double current = axes.contains(axis) ? axes.value(axis) : defaultForAxis(axis);
    if (qFuzzyCompare(v, current))
        return;
    if (qFuzzyCompare(v, defaultForAxis(axis))) {
        axes.remove(axis);
        if (axes.isEmpty())
            m_thresholds.remove(uuid);
    } else {
        axes.insert(axis, v);
    }
    emit thresholdsChanged();
    saveConfig();
    if (!m_gpus.isEmpty()) {
        applyAlerts();
        emit gpusChanged();
    }
}

void Backend::resetThresholds(const QString &uuid) {
    if (uuid.isEmpty())
        return;
    if (!m_thresholds.contains(uuid))
        return;
    m_thresholds.remove(uuid);
    emit thresholdsChanged();
    saveConfig();
    if (!m_gpus.isEmpty()) {
        applyAlerts();
        emit gpusChanged();
    }
}

// v0.19.5 — lazy main-window support. See backend.h for the reasoning.

void Backend::setLazyMainWindow(QQmlApplicationEngine *engine, const QString &qmlUrl) {
    m_lazyEngine = engine;
    m_lazyMainQml = qmlUrl;
    // Publish a null mainWindow so Tray.qml's guards (`if (!mainWindow)`)
    // behave until the first showMainWindow() call creates one.
    if (m_lazyEngine)
        m_lazyEngine->rootContext()->setContextProperty(
            "mainWindow", QVariant::fromValue<QObject *>(nullptr));
}

void Backend::showMainWindow() {
    if (!m_mainWindow && m_lazyEngine && !m_lazyMainQml.isEmpty()) {
        QQmlComponent component(m_lazyEngine, QUrl(m_lazyMainQml));
        if (component.isError()) {
            qWarning("gpuwatch: lazy Main.qml load failed: %s",
                qPrintable(component.errorString()));
            return;
        }
        QObject *obj = component.create(m_lazyEngine->rootContext());
        if (!obj) {
            qWarning("gpuwatch: lazy Main.qml instantiate failed");
            return;
        }
        m_mainWindow = obj;
        m_lazyEngine->rootContext()->setContextProperty(
            "mainWindow", QVariant::fromValue<QObject *>(m_mainWindow));
        // v0.19.7 — keep the window alive once created. Earlier
        // versions destroyed the QQuickWindow on hide to try to free
        // its scene graph + /dev/nvidia* fds, but QQmlComponent::create
        // followed by deleteLater does NOT release Qt's EGL/OpenGL
        // resources: every open/close cycle leaked fds and climbed
        // RSS by ~5 MB/sec under light use, eventually OOM-killing
        // the service. v0.19.5's lazy *first create* is the real fix
        // for the hidden-at-startup case (measured 109 MB flat, zero
        // /dev/nvidia* fds when the window is never opened). After
        // the first show, we keep that one window and just toggle
        // visibility, like v0.18.1 did. Bounded cost: one GL context
        // for the service lifetime after first use, versus unbounded
        // growth per cycle.
    }
    if (m_mainWindow) {
        m_mainWindow->setProperty("visibility", 2 /* AutomaticVisibility */);
        m_mainWindow->setProperty("visible", true);
        QMetaObject::invokeMethod(m_mainWindow, "raise");
        QMetaObject::invokeMethod(m_mainWindow, "requestActivate");
    }
}

void Backend::hideMainWindow() {
    if (m_mainWindow)
        m_mainWindow->setProperty("visible", false);
}

QVariantList Backend::hosts() const {
    // One entry per host, not per source: an SSH alias with both nvidia
    // and intel sources collapses to a single row carrying both vendor
    // slugs. Local sources are emitted individually so the user can see
    // each vendor as its own pill — most machines have one local source
    // anyway, and when they don't the vendor breakdown is genuinely
    // informative (an NVIDIA+Intel laptop should show both).
    QVariantList out;
    QHash<QString, int> aliasIndex;  // alias → index into out
    QStringList aliasOrder;
    for (auto *src : m_sources) {
        if (src->isLocal()) {
            QVariantMap h;
            h["id"] = src->id();
            h["kind"] = "local";
            h["alias"] = QString();
            h["displayName"] = src->displayName();
            const auto s = src->status();
            h["status"] = s == GpuSource::Ok       ? "ok"
                          : s == GpuSource::Polling ? "polling"
                          : s == GpuSource::Offline ? "offline"
                                                    : "pending";
            h["lastSeenMs"] = src->lastUpdatedMs();
            h["error"] = src->lastError();
            h["vendors"] = QStringList{vendorSlug(src->vendor())};
            // Even on a local host, keep a per-vendor breakdown so QML
            // can render identical rows for local and remote hosts.
            QVariantMap srow;
            srow["vendor"] = vendorSlug(src->vendor());
            srow["status"] = h["status"];
            srow["error"] = src->lastError();
            srow["lastSeenMs"] = src->lastUpdatedMs();
            h["sources"] = QVariantList{srow};
            out.append(h);
            continue;
        }

        const QString alias = src->sshAlias();
        const QString slug = vendorSlug(src->vendor());
        if (!aliasIndex.contains(alias)) {
            QVariantMap h;
            h["id"] = "ssh:" + alias;
            h["kind"] = "ssh";
            h["alias"] = alias;
            h["displayName"] = src->displayName();
            h["vendors"] = QStringList{slug};
            // Status aggregated across sources — "ok" only if all are ok,
            // "offline" if any is offline. Seeded from the first source
            // and updated as we see more.
            const auto s = src->status();
            h["status"] = s == GpuSource::Ok       ? "ok"
                          : s == GpuSource::Polling ? "polling"
                          : s == GpuSource::Offline ? "offline"
                                                    : "pending";
            h["lastSeenMs"] = src->lastUpdatedMs();
            h["error"] = src->lastError();
            QVariantMap srow0;
            srow0["vendor"] = slug;
            srow0["status"] = h["status"];
            srow0["error"] = src->lastError();
            srow0["lastSeenMs"] = src->lastUpdatedMs();
            h["sources"] = QVariantList{srow0};
            aliasOrder.append(alias);
            aliasIndex.insert(alias, out.size());
            out.append(h);
        } else {
            QVariantMap h = out[aliasIndex.value(alias)].toMap();
            QStringList v = h.value("vendors").toStringList();
            if (!v.contains(slug))
                v.append(slug);
            h["vendors"] = v;
            // Worst-status wins (offline > pending > polling > ok) so the
            // user sees red as soon as any one vendor stream drops.
            const QString worse[] = {"ok", "polling", "pending", "offline"};
            const QString cur = h.value("status").toString();
            const auto curRank = std::find(std::begin(worse), std::end(worse), cur) - std::begin(worse);
            QString incoming;
            switch (src->status()) {
                case GpuSource::Ok:      incoming = "ok"; break;
                case GpuSource::Polling: incoming = "polling"; break;
                case GpuSource::Offline: incoming = "offline"; break;
                default:                 incoming = "pending"; break;
            }
            const auto inRank = std::find(std::begin(worse), std::end(worse), incoming) - std::begin(worse);
            if (inRank > curRank)
                h["status"] = incoming;
            h["lastSeenMs"] = qMax(h.value("lastSeenMs").toLongLong(), src->lastUpdatedMs());
            if (h.value("error").toString().isEmpty())
                h["error"] = src->lastError();
            QVariantList srows = h.value("sources").toList();
            QVariantMap srow;
            srow["vendor"] = slug;
            srow["status"] = incoming;
            srow["error"] = src->lastError();
            srow["lastSeenMs"] = src->lastUpdatedMs();
            srows.append(srow);
            h["sources"] = srows;
            out[aliasIndex.value(alias)] = h;
        }
    }
    return out;
}

QList<GpuSource::Vendor> Backend::probeSshVendors(const QString &alias) {
    // One SSH call reads the host's /sys/class/drm vendor ids and tests
    // for each vendor's CLI on PATH. Case statement mirrors
    // detectLocalVendors(): 0x10de+nvidia-smi, 0x8086+intel_gpu_top, and
    // 0x1002 with NO CLI gate — v0.20.2 moved the AMD source to a
    // two-track emitter (rocm-smi when present, sysfs/hwmon/DRM
    // otherwise), so a non-ROCm amdgpu card is still a valid AMD
    // source. The local path was fixed in v0.20.2; this remote path
    // was missed until v0.21.1.
    //
    // Shell is kept POSIX so the probe survives on hosts whose default
    // login shell isn't bash (busybox, dash, zsh). `set -e` is deliberately
    // off: a missing `/sys/class/drm` (very old kernel or container) is
    // treated as "nothing detected", not a probe failure.
    const QString script =
        "v=''; "
        "for f in /sys/class/drm/card*/device/vendor; do "
        "  [ -f \"$f\" ] || continue; "
        "  r=$(cat \"$f\" 2>/dev/null); "
        "  case \"$r\" in "
        "    0x10de) command -v nvidia-smi >/dev/null 2>&1 && v=\"$v nvidia\" ;; "
        "    0x8086) command -v intel_gpu_top >/dev/null 2>&1 && v=\"$v intel\" ;; "
        "    0x1002) v=\"$v amd\" ;; "
        "  esac; "
        "done; "
        "echo \"$v\" | tr ' ' '\\n' | sort -u | grep -v '^$' | tr '\\n' ','";

    QProcess proc;
    proc.setProgram("ssh");
    proc.setArguments({
        "-o", "BatchMode=yes",
        "-o", "ConnectTimeout=3",
        "-o", "ServerAliveInterval=2",
        "-o", "ServerAliveCountMax=2",
        alias, "sh", "-c", script,
    });
    proc.start();
    if (!proc.waitForStarted(1000))
        return {};
    // 5s total — fits the slow-SSH case without stalling the Hosts dialog.
    if (!proc.waitForFinished(5000)) {
        proc.kill();
        proc.waitForFinished(500);
        return {};
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return {};

    const QString raw = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    QList<GpuSource::Vendor> out;
    for (const QString &slug : raw.split(',', Qt::SkipEmptyParts)) {
        const GpuSource::Vendor v = vendorFromSlug(slug);
        if (!out.contains(v))
            out.append(v);
    }
    return out;
}

GpuSource *Backend::addSshSources(const QString &alias, const QString &displayName,
                                  const QList<GpuSource::Vendor> &vendors) {
    // One GpuSource per vendor; each gets its own ssh:<alias>:<vendor> id
    // so the existing sparkline-history and threshold maps don't collide.
    // The first source is returned so addHost() can start() it — the rest
    // start together on the next tick.
    GpuSource *first = nullptr;
    for (GpuSource::Vendor v : vendors) {
        auto *src = new GpuSource(this);
        src->setId(QString("ssh:%1:%2").arg(alias, vendorSlug(v)));
        src->setDisplayName(displayName.isEmpty() ? alias : displayName);
        src->configureSsh(v, alias,
                          v == GpuSource::VendorNvidia ? defaultQueryArgs() : QStringList{});
        connectSource(src);
        m_sources.append(src);
        if (!first) first = src;
    }
    return first;
}

void Backend::addHost(const QString &alias, const QString &displayName) {
    const QString a = alias.trimmed();
    if (a.isEmpty())
        return;
    // No duplicates — any source with this alias already present counts.
    for (auto *s : std::as_const(m_sources))
        if (s->sshAlias() == a)
            return;

    // Probe the remote for vendors we can poll. Any failure (no SSH key,
    // host down, slow handshake past 5 s, no matching GPUs or tooling)
    // falls back to NVIDIA so users adding a known-NVIDIA host don't get
    // an empty panel on a transient network hiccup.
    QList<GpuSource::Vendor> vendors = probeSshVendors(a);
    if (vendors.isEmpty())
        vendors.append(GpuSource::VendorNvidia);

    GpuSource *first = addSshSources(a, displayName, vendors);
    emit hostsChanged();
    saveConfig();
    if (first && m_started && !m_paused) {
        // Start every source that belongs to this host, not just the first
        // one — they were all appended by addSshSources().
        for (auto *s : std::as_const(m_sources))
            if (s->sshAlias() == a)
                s->start();
    }
}

void Backend::removeHost(const QString &id) {
    // Never remove a local source — only SSH hosts are user-removable.
    // `id` is the host-level id `ssh:<alias>`; every source that shares
    // that alias (one per vendor the remote has) goes with it.
    const QString prefix = QStringLiteral("ssh:");
    if (!id.startsWith(prefix))
        return;
    const QString alias = id.mid(prefix.size());
    bool removed = false;
    for (int i = m_sources.size() - 1; i >= 0; --i) {
        if (m_sources[i]->isLocal())
            continue;
        if (m_sources[i]->sshAlias() != alias)
            continue;
        GpuSource *s = m_sources.takeAt(i);
        s->stop();
        s->deleteLater();
        removed = true;
    }
    if (removed) {
        aggregate();
        applyAlerts();
        emit gpusChanged();
        emit hostsChanged();
        saveConfig();
    }
}

void Backend::renameHost(const QString &id, const QString &displayName) {
    // Host-level rename: every source sharing the alias gets the new
    // display name so the window groups them under one header.
    const QString prefix = QStringLiteral("ssh:");
    if (!id.startsWith(prefix))
        return;
    const QString alias = id.mid(prefix.size());
    bool any = false;
    for (auto *src : std::as_const(m_sources)) {
        if (src->sshAlias() != alias)
            continue;
        src->setDisplayName(displayName.isEmpty() ? alias : displayName);
        any = true;
    }
    if (any) {
        emit hostsChanged();
        saveConfig();
        aggregate();
        emit gpusChanged();
    }
}

void Backend::setPrometheusConfig(quint16 port, const QString &listen) {
    m_prometheusPort = port;
    m_prometheusListen = listen.isEmpty() ? QStringLiteral("127.0.0.1") : listen;
    saveConfig();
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

    // Alerts block holds UI-level toggles. Absent → leave at defaults
    // (audible alerts on).
    const QJsonObject alerts = root.value("alerts").toObject();
    if (alerts.contains("audibleMuted"))
        m_audibleAlertsMuted = alerts.value("audibleMuted").toBool();

    // Prometheus block is optional; absent fields keep the current
    // defaults (0 port = disabled, 127.0.0.1 listen).
    const QJsonObject prom = root.value("prometheus").toObject();
    if (prom.contains("port"))
        m_prometheusPort = static_cast<quint16>(
            std::clamp(prom.value("port").toInt(0), 0, 65535));
    if (prom.contains("listen"))
        m_prometheusListen = prom.value("listen").toString();
    if (prom.contains("token"))
        m_prometheusToken = prom.value("token").toString();

    // #15 — start minimized to tray (overrides the persisted
    // visibility state at --quiet startup).
    const QJsonObject ui = root.value("ui").toObject();
    if (ui.contains("startMinimized"))
        m_startMinimized = ui.value("startMinimized").toBool();

    // #14 — per-UUID display-name / color overrides.
    const QJsonObject overrides = root.value("gpuOverrides").toObject();
    m_gpuOverrides.clear();
    for (auto it = overrides.begin(); it != overrides.end(); ++it) {
        const QJsonObject o = it.value().toObject();
        QVariantMap entry;
        const QString dn = o.value("displayName").toString().trimmed();
        if (!dn.isEmpty()) entry.insert("displayName", dn);
        const QString c = o.value("color").toString().trimmed();
        if (!c.isEmpty())  entry.insert("color", c);
        if (!entry.isEmpty())
            m_gpuOverrides.insert(it.key(), entry);
    }

    // #11 — SQLite history DB. If nothing was explicitly set via
    // --db / setHistoryDb, pull the configured path (or the default)
    // and open it now.
    const QString cfgDb = root.value("historyDb").toString();
    if (!cfgDb.isEmpty() && m_historyDbPath.isEmpty())
        setHistoryDb(cfgDb);

    // Thresholds moved from flat {uuid: celsius} to nested
    // {uuid: {axis: value}} in v0.18. Load both: a bare number is
    // treated as the temperature axis.
    const QJsonObject thresholds = root.value("thresholds").toObject();
    m_thresholds.clear();
    for (auto it = thresholds.begin(); it != thresholds.end(); ++it) {
        const QJsonValue v = it.value();
        QHash<QString, double> axes;
        if (v.isObject()) {
            const QJsonObject obj = v.toObject();
            for (const QString &axis : axisNames()) {
                if (!obj.contains(axis)) continue;
                const auto [lo, hi] = axisRange(axis);
                const double val = std::clamp(obj.value(axis).toDouble(defaultForAxis(axis)), lo, hi);
                if (!qFuzzyCompare(val, defaultForAxis(axis)))
                    axes.insert(axis, val);
            }
        } else if (v.isDouble()) {
            // Legacy single-double = temperature in °C.
            const double val = std::clamp(v.toDouble(kDefaultTempC), 30.0, 110.0);
            if (!qFuzzyCompare(val, kDefaultTempC))
                axes.insert("temp", val);
        }
        if (!axes.isEmpty())
            m_thresholds.insert(it.key(), axes);
    }

    const QJsonArray hosts = root.value("hosts").toArray();
    bool migrated = false;
    for (const QJsonValue &v : hosts) {
        const QJsonObject h = v.toObject();
        const QString alias = h.value("alias").toString().trimmed();
        if (alias.isEmpty())
            continue;
        // Already loaded (shouldn't normally happen — fresh load clears
        // SSH sources via setConfigPath — but staying idempotent is cheap).
        bool have = false;
        for (auto *s : std::as_const(m_sources))
            if (s->sshAlias() == alias) { have = true; break; }
        if (have)
            continue;

        // Vendors array added in v0.14; older configs don't have it.
        // Migration path: probe once and persist the result so the next
        // launch skips the SSH round trip. If the probe can't reach the
        // host, cache nothing (so we retry next launch) but add a NVIDIA
        // source anyway — that's the v0.13.x behaviour.
        QList<GpuSource::Vendor> vendors;
        if (h.contains("vendors")) {
            for (const QJsonValue &slug : h.value("vendors").toArray())
                vendors.append(vendorFromSlug(slug.toString()));
        } else {
            vendors = probeSshVendors(alias);
            if (!vendors.isEmpty())
                migrated = true;  // trigger saveConfig after the loop
        }
        if (vendors.isEmpty())
            vendors.append(GpuSource::VendorNvidia);

        addSshSources(alias, h.value("displayName").toString(), vendors);
    }
    if (migrated)
        saveConfig();
}

void Backend::saveConfig() {
    if (m_configPath.isEmpty())
        return;
    QDir().mkpath(QFileInfo(m_configPath).absolutePath());

    QJsonObject thresholds;
    for (auto it = m_thresholds.constBegin(); it != m_thresholds.constEnd(); ++it) {
        QJsonObject axes;
        for (auto ax = it->constBegin(); ax != it->constEnd(); ++ax)
            axes.insert(ax.key(), ax.value());
        if (!axes.isEmpty())
            thresholds.insert(it.key(), axes);
    }

    QJsonObject alerts;
    alerts.insert("audibleMuted", m_audibleAlertsMuted);

    QJsonObject prom;
    prom.insert("port", int(m_prometheusPort));
    prom.insert("listen", m_prometheusListen);
    if (!m_prometheusToken.isEmpty())
        prom.insert("token", m_prometheusToken);

    QJsonObject ui;
    ui.insert("startMinimized", m_startMinimized);

    QJsonObject overrides;
    for (auto it = m_gpuOverrides.constBegin(); it != m_gpuOverrides.constEnd(); ++it) {
        QJsonObject entry;
        if (it->contains("displayName"))
            entry.insert("displayName", it->value("displayName").toString());
        if (it->contains("color"))
            entry.insert("color", it->value("color").toString());
        if (!entry.isEmpty())
            overrides.insert(it.key(), entry);
    }

    // Gather sources per alias: one host entry carries every vendor
    // detected for that alias, not one entry per source.
    QHash<QString, QJsonObject> perHost;
    QStringList aliasOrder;  // preserve order of first appearance
    for (GpuSource *src : std::as_const(m_sources)) {
        if (src->isLocal())
            continue;
        const QString alias = src->sshAlias();
        if (!perHost.contains(alias)) {
            QJsonObject h;
            h.insert("alias", alias);
            h.insert("displayName", src->displayName());
            h.insert("vendors", QJsonArray{});
            perHost.insert(alias, h);
            aliasOrder.append(alias);
        }
        QJsonObject &h = perHost[alias];
        QJsonArray vendors = h.value("vendors").toArray();
        vendors.append(vendorSlug(src->vendor()));
        h.insert("vendors", vendors);
    }
    QJsonArray hosts;
    for (const QString &alias : aliasOrder)
        hosts.append(perHost.value(alias));

    QJsonObject root;
    root.insert("thresholds", thresholds);
    root.insert("hosts", hosts);
    root.insert("alerts", alerts);
    root.insert("prometheus", prom);
    root.insert("ui", ui);
    if (!overrides.isEmpty())
        root.insert("gpuOverrides", overrides);
    if (!m_historyDbPath.isEmpty())
        root.insert("historyDb", m_historyDbPath);
    QFile f(m_configPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
}
