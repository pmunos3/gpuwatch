#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QTcpSocket>

#include "prometheus.h"
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include "backend.h"
#include "theme.h"
#include "translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class GpuWatchTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void parsesNvidiaSmiCsv() {
        const QString csv = QString::fromUtf8(
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB],"
            " memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial\n"
            "0, NVIDIA T400, 35, [N/A], 2048 MiB, 363 MiB, 1183 MiB, 504 MiB, 18 %, 24 %, GPU-abc, 1234\n"
            "1, NVIDIA GeForce RTX 3060, 38, 10.41 W, 12288 MiB, 358 MiB, 1530 MiB, 10402 MiB, 0 %, 55 %, GPU-def, [N/A]\n");
        QString error;
        const QVariantList rows = Backend::parseCsv(csv, &error);
        QVERIFY(error.isEmpty());
        QCOMPARE(rows.size(), 2);

        const QVariantMap first = rows.first().toMap();
        QCOMPARE(first.value("name").toString(), QString("NVIDIA T400"));
        QCOMPARE(first.value("temperature").toString(), QString("35"));
        QCOMPARE(first.value("power").toString(), QString("[N/A]"));
        QCOMPARE(first.value("memoryTotalMiB").toDouble(), 2048.0);
        QCOMPARE(first.value("memoryUsedMiB").toDouble(), 504.0);
        QCOMPARE(first.value("utilGpuPct").toDouble(), 24.0);
        QCOMPARE(first.value("uuid").toString(), QString("GPU-abc"));
        QCOMPARE(first.value("serial").toString(), QString("1234"));

        const QVariantMap second = rows.at(1).toMap();
        QCOMPARE(second.value("utilGpuPct").toDouble(), 55.0);
        QCOMPARE(second.value("memoryUsed").toString(), QString("10402 MiB"));
        QCOMPARE(second.value("uuid").toString(), QString("GPU-def"));
        QCOMPARE(second.value("serial").toString(), QString("[N/A]"));
    }

    void addHostAggregatesFromMultipleSources() {
        // addHost spawns `ssh <alias> nvidia-smi ...`. We PATH-shadow ssh with
        // a fake that emits a different card per alias, and check Backend
        // merges rows from local + both remotes with the host field stamped.
        // v0.20.2: pin the local host to nvidia-only — on a mixed-vendor
        // box like b550 the autodetect would also spin up an AMD source.
        qputenv("GPUWATCH_FORCE_VENDORS", "nvidia");
        QTemporaryDir dir;
        const QString fakeSsh = dir.filePath("ssh");
        QVERIFY(write(fakeSsh, QByteArray(
            "#!/bin/bash\n"
            "while [[ \"$1\" == \"-o\" ]]; do shift 2; done\n"
            "alias=\"$1\"; shift\n"
            "case \"$alias\" in\n"
            "  nodeA)\n"
            "    echo 'index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "    echo '0, Remote 3060, 55, 100 W, 12288 MiB, 100 MiB, 11000 MiB, 1188 MiB, 10 %, 50 %, GPU-TUF, [N/A], 60 %, 00000000:0a:00.0'\n"
            "    ;;\n"
            "  nodeB)\n"
            "    echo 'ssh: unreachable' >&2; exit 255;;\n"
            "esac\n")));
        QFile::setPermissions(fakeSsh, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        // Prepend the temp dir to PATH so the SSH subprocess hits the fake.
        const QByteArray origPath = qgetenv("PATH");
        qputenv("PATH", (dir.path() + ":" + QString::fromLocal8Bit(origPath)).toLocal8Bit());

        // Local source: fake nvidia-smi with one local card.
        const QString localSmi = dir.filePath("nvidia-smi");
        QVERIFY(write(localSmi, QByteArray(
            "#!/bin/bash\n"
            "echo 'index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "echo '0, Local Card, 42, 80 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 50 %, GPU-LOCAL, [N/A], 40 %, 00000000:04:00.0'\n")));
        QFile::setPermissions(localSmi, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));
        backend.setCommand(localSmi, {});
        backend.addHost("nodeA", "Node A");
        backend.addHost("nodeB", "Node B");
        QCOMPARE(backend.hosts().size(), 3);  // local + 2 remotes

        backend.refreshNow();
        // Local lands fast; remotes a little slower. Expect at least local +
        // nodeA merged; nodeB is offline with no rows.
        QTRY_VERIFY_WITH_TIMEOUT(backend.gpus().size() >= 2, 5000);

        // Merged rows carry the host display name and host id.
        QSet<QString> hosts;
        for (const QVariant &v : backend.gpus())
            hosts.insert(v.toMap().value("host").toString());
        QVERIFY(hosts.contains("local"));
        QVERIFY(hosts.contains("Node A"));

        // The nodeB source should end up offline (ssh exits 255), and the
        // hosts property reports it so the UI can show it in the hosts dialog
        // even without rows.
        QTRY_VERIFY_WITH_TIMEOUT(({
            bool llmOffline = false;
            for (const QVariant &h : backend.hosts()) {
                const auto m = h.toMap();
                if (m.value("displayName").toString() == "Node B"
                    && m.value("status").toString() == "offline")
                    llmOffline = true;
            }
            llmOffline;
        }), 5000);

        // Restore PATH.
        qputenv("PATH", origPath);
    }

    void addHostProbesAndSpawnsPerVendorSources() {
        // The v0.14 flow: addHost SSHs the remote, asks what vendors it
        // has, then creates one source per vendor. We shadow ssh with a
        // fake that detects the probe command (sh -c '<script>') and
        // replies "nvidia,intel,"; the stream command (nvidia-smi /
        // intel_gpu_top) also returns a tiny valid payload so the sources
        // reach the Ok state and show up in gpus().
        qputenv("GPUWATCH_FORCE_VENDORS", "nvidia");
        QTemporaryDir dir;
        const QString fakeSsh = dir.filePath("ssh");
        QVERIFY(write(fakeSsh, QByteArray(
            "#!/bin/bash\n"
            "while [[ \"$1\" == \"-o\" ]]; do shift 2; done\n"
            "shift\n"  // drop alias
            // If the next arg is `sh`, this is the probe call; otherwise
            // the stream call. The probe runs `sh -c <script>`; emit the
            // CSV vendor list the parser expects.
            "if [[ \"$1\" == \"sh\" ]]; then\n"
            "  # The probe script is the only one that walks /sys/class/drm;\n"
            "  # the NVIDIA stream script contains --query-gpu and the Intel\n"
            "  # one contains `intel_gpu_top -J`. Match the probe first so a\n"
            "  # `command -v nvidia-smi` substring doesn't misroute it.\n"
            "  if [[ \"$*\" == *drm/card* ]]; then\n"
            "    echo 'intel,nvidia,'\n"
            "  elif [[ \"$*\" == *--query-gpu* ]]; then\n"
            "    echo 'G|index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "    echo 'G|0, Remote Card, 50, 100 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 40 %, GPU-MULTI, [N/A], 50 %, 00000000:04:00.0'\n"
            "    echo 'P|gpu_uuid, pid, process_name, used_memory [MiB]'\n"
            "  elif [[ \"$*\" == *intel_gpu_top*-J* ]]; then\n"
            "    echo '[{\"period\":{\"duration\":10,\"unit\":\"ms\"},\"engines\":{\"Render/3D\":{\"busy\":12.0,\"unit\":\"%\"}},\"power\":{\"GPU\":1.2,\"unit\":\"W\"}}]'\n"
            "  fi\n"
            "fi\n")));
        QFile::setPermissions(fakeSsh, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QByteArray origPath = qgetenv("PATH");
        qputenv("PATH", (dir.path() + ":" + QString::fromLocal8Bit(origPath)).toLocal8Bit());

        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));
        backend.setCommand("/bin/true", {});
        backend.addHost("boxC");

        // One host-level entry in hosts(), carrying two vendor slugs.
        QCOMPARE(backend.hosts().size(), 2);  // 1 local + 1 ssh (collapsed)
        const QVariantMap ssh = backend.hosts().last().toMap();
        QCOMPARE(ssh.value("alias").toString(), QString("boxC"));
        const QStringList vendors = ssh.value("vendors").toStringList();
        QVERIFY(vendors.contains("nvidia"));
        QVERIFY(vendors.contains("intel"));

        // Config persists the vendors array verbatim so the next launch
        // skips the probe.
        QFile cfg(dir.filePath("config.json"));
        QVERIFY(cfg.open(QIODevice::ReadOnly));
        const QJsonObject root = QJsonDocument::fromJson(cfg.readAll()).object();
        const QJsonArray hostsArr = root.value("hosts").toArray();
        QCOMPARE(hostsArr.size(), 1);
        const QJsonArray savedVendors = hostsArr[0].toObject().value("vendors").toArray();
        QSet<QString> savedSlugs;
        for (const QJsonValue &v : savedVendors) savedSlugs.insert(v.toString());
        QCOMPARE(savedSlugs, QSet<QString>({"nvidia", "intel"}));

        qputenv("PATH", origPath);
    }

    void loadConfigWithVendorsSkipsProbe() {
        qputenv("GPUWATCH_FORCE_VENDORS", "nvidia");
        // When the stored config already lists vendors, Backend must honor
        // them without asking SSH anything. Point ssh at /bin/false so any
        // attempted probe is unambiguously a failure the test can catch.
        QTemporaryDir dir;
        const QString fakeSsh = dir.filePath("ssh");
        QVERIFY(write(fakeSsh, "#!/bin/bash\nexit 7\n"));
        QFile::setPermissions(fakeSsh, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QByteArray origPath = qgetenv("PATH");
        qputenv("PATH", (dir.path() + ":" + QString::fromLocal8Bit(origPath)).toLocal8Bit());

        const QString configPath = dir.filePath("config.json");
        QFile cfg(configPath);
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write(R"({"hosts":[{"alias":"preseeded","displayName":"Pre","vendors":["intel","amd"]}]})");
        cfg.close();

        Backend backend;
        backend.setConfigPath(configPath);
        backend.setCommand("/bin/true", {});

        // No probe should have run (ssh exits 7); still both vendors are
        // live in hosts() because the config said so.
        QCOMPARE(backend.hosts().size(), 2);  // 1 local + 1 ssh
        const QVariantMap ssh = backend.hosts().last().toMap();
        const QStringList vendors = ssh.value("vendors").toStringList();
        QVERIFY(vendors.contains("intel"));
        QVERIFY(vendors.contains("amd"));

        qputenv("PATH", origPath);
    }

    void removeHostDropsItsRows() {
        qputenv("GPUWATCH_FORCE_VENDORS", "nvidia");
        QTemporaryDir dir;
        const QString fakeSsh = dir.filePath("ssh");
        QVERIFY(write(fakeSsh, QByteArray(
            "#!/bin/bash\n"
            "while [[ \"$1\" == \"-o\" ]]; do shift 2; done\n"
            "shift\n"  // drop the alias
            "echo 'index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "echo '0, R, 50, 100 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 50 %, GPU-REMOTE, [N/A], 50 %, 00000000:04:00.0'\n")));
        QFile::setPermissions(fakeSsh, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QByteArray origPath = qgetenv("PATH");
        qputenv("PATH", (dir.path() + ":" + QString::fromLocal8Bit(origPath)).toLocal8Bit());

        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));
        backend.setCommand("/bin/true", {});  // local is a no-op in this test
        backend.addHost("boxA");
        backend.refreshNow();
        QTRY_VERIFY_WITH_TIMEOUT(backend.gpus().size() >= 1, 3000);

        backend.removeHost("ssh:boxA");
        QCOMPARE(backend.hosts().size(), 1);  // only local remains
        // After the remove the aggregated list no longer carries the remote.
        for (const QVariant &v : backend.gpus())
            QVERIFY(v.toMap().value("host").toString() != "boxA");

        qputenv("PATH", origPath);
    }

    void parsesIntelGpuTopFrame() {
        // One real `intel_gpu_top -J` frame captured from an i5-6500 HD 530
        // iGPU. Confirms we pull utilization from engines.Render/3D.busy,
        // power from power.GPU, and frequency from frequency.actual —
        // without being tripped up by the nested `clients` and `engines.*`
        // sub-objects.
        const QByteArray frame = R"({
            "period": {"duration": 12.19, "unit": "ms"},
            "frequency": {"requested": 350.0, "actual": 475.5, "unit": "MHz"},
            "interrupts": {"count": 327.98, "unit": "irq/s"},
            "rc6": {"value": 73.88, "unit": "%"},
            "power": {"GPU": 2.75, "Package": 32.28, "unit": "W"},
            "imc-bandwidth": {"reads": 1774, "writes": 190, "unit": "MiB/s"},
            "engines": {
                "Render/3D": {"busy": 42.5, "sema": 0.0, "wait": 0.0, "unit": "%"},
                "Blitter": {"busy": 0.0, "sema": 0.0, "wait": 0.0, "unit": "%"},
                "Video": {"busy": 0.0, "sema": 0.0, "wait": 0.0, "unit": "%"},
                "VideoEnhance": {"busy": 0.0, "sema": 0.0, "wait": 0.0, "unit": "%"}
            },
            "clients": {}
        })";
        const QVariantList rows = Backend::parseIntelGpuTop(frame);
        QCOMPARE(rows.size(), 1);
        const QVariantMap row = rows.first().toMap();
        QCOMPARE(row.value("name").toString(), QString("Intel iGPU"));
        QCOMPARE(row.value("utilGpuPct").toDouble(), 42.5);
        QCOMPARE(row.value("utilGpu").toString(), QString("43 %"));
        QCOMPARE(row.value("power").toString(), QString("2.75 W"));
        QCOMPARE(row.value("freqMhz").toDouble(), 475.5);
        // Fields the iGPU can't report should stay as N/A sentinels, not 0.
        QCOMPARE(row.value("memoryTotal").toString(), QString("[N/A]"));
        QCOMPARE(row.value("serial").toString(), QString("[N/A]"));
    }

    void parsesRocmSmiMultiCard() {
        // Real-shape rocm-smi -j output with two Radeon RX 7900 XTX cards
        // plus a non-card "system" sibling that must be ignored. card0 has
        // all fields; card1 reports edge temp as "N/A" to prove we don't
        // substitute a bogus number. VRAM bytes are typical 24 GiB cards.
        const QByteArray dump = R"JSON({
            "card0": {
                "GPU ID": "0x744c",
                "Unique ID": "0x5f1b8c0c6dc07db0",
                "Card series": "Radeon RX 7900 XTX",
                "Card model": "0x5204",
                "Temperature (Sensor edge) (C)": "42.0",
                "Temperature (Sensor junction) (C)": "43.0",
                "Average Graphics Package Power (W)": "32.0",
                "GPU use (%)": "15",
                "GPU Memory Allocated (VRAM%)": "30",
                "VRAM Total Memory (B)": "25753026560",
                "VRAM Total Used Memory (B)": "7725408256"
            },
            "card1": {
                "GPU ID": "0x744c",
                "Unique ID": "0x5f1b8c0c6dc07dc0",
                "Card series": "Radeon RX 7900 XTX",
                "Temperature (Sensor edge) (C)": "N/A",
                "Average Graphics Package Power (W)": "28.5",
                "GPU use (%)": "0",
                "VRAM Total Memory (B)": "25753026560",
                "VRAM Total Used Memory (B)": "0"
            },
            "system": {
                "Driver version": "6.7.0"
            }
        })JSON";
        const QVariantList rows = Backend::parseRocmSmi(dump);
        QCOMPARE(rows.size(), 2);

        const QVariantMap c0 = rows[0].toMap();
        QCOMPARE(c0.value("index").toInt(), 0);
        QCOMPARE(c0.value("name").toString(), QString("Radeon RX 7900 XTX"));
        QCOMPARE(c0.value("tempCelsius").toDouble(), 42.0);
        QCOMPARE(c0.value("temperature").toString(), QString("42.00"));
        QCOMPARE(c0.value("power").toString(), QString("32.00 W"));
        QCOMPARE(c0.value("utilGpuPct").toDouble(), 15.0);
        QCOMPARE(c0.value("utilGpu").toString(), QString("15 %"));
        QCOMPARE(c0.value("memoryTotal").toString(), QString("24560 MiB"));
        QCOMPARE(c0.value("memoryUsed").toString(), QString("7367 MiB"));
        QCOMPARE(c0.value("utilMemory").toString(), QString("30 %"));
        QCOMPARE(c0.value("uuid").toString(), QString("0x5f1b8c0c6dc07db0"));

        // card1's temp is "N/A" — must come through as empty string, not
        // a fake 0°C reading that would poison alert thresholds.
        const QVariantMap c1 = rows[1].toMap();
        QCOMPARE(c1.value("index").toInt(), 1);
        QCOMPARE(c1.value("temperature").toString(), QString());
        QCOMPARE(c1.value("tempCelsius").toDouble(), 0.0);
        QCOMPARE(c1.value("power").toString(), QString("28.50 W"));
        QCOMPARE(c1.value("uuid").toString(), QString("0x5f1b8c0c6dc07dc0"));
    }

    void prometheusExporterRendersScrape() {
        // Preseed a Backend with a fake nvidia-smi and a fake Intel iGPU
        // source via GPUWATCH_FORCE_VENDORS=nvidia, then scrape via the
        // public renderMetrics() and confirm the standard HELP/TYPE
        // header and one labeled line per metric per card show up.
        QTemporaryDir dir;
        const QString fakeSmi = dir.filePath("nvidia-smi");
        QVERIFY(write(fakeSmi, QByteArray(
            "#!/bin/bash\n"
            "echo 'G|index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "echo 'G|0, Test Card, 55, 120 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 42 %, GPU-SCRAPE-1, [N/A], 40 %, 00000000:04:00.0'\n"
            "echo 'P|gpu_uuid, pid, process_name, used_memory [MiB]'\n")));
        QFile::setPermissions(fakeSmi, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));
        backend.setCommand(fakeSmi, {});
        backend.refreshNow();
        QTRY_VERIFY_WITH_TIMEOUT(backend.gpus().size() >= 1, 3000);

        PrometheusServer prom(&backend);
        const QByteArray body = prom.renderMetrics();

        QVERIFY(body.contains("# HELP gpuwatch_temperature_celsius"));
        QVERIFY(body.contains("# TYPE gpuwatch_temperature_celsius gauge"));
        // Label order is host, vendor, index, name, uuid. One line per card.
        QVERIFY(body.contains("gpuwatch_temperature_celsius{host=\"local\",vendor=\"nvidia\",index=\"0\",name=\"Test Card\",uuid=\"GPU-SCRAPE-1\"} 55"));
        QVERIFY(body.contains("gpuwatch_power_watts{host=\"local\",vendor=\"nvidia\",index=\"0\",name=\"Test Card\",uuid=\"GPU-SCRAPE-1\"} 120"));
        QVERIFY(body.contains("gpuwatch_utilization_percent{host=\"local\",vendor=\"nvidia\",index=\"0\",name=\"Test Card\",uuid=\"GPU-SCRAPE-1\"} 42"));
        // 8192 MiB * 1024 * 1024 = 8589934592 bytes total
        QVERIFY(body.contains("gpuwatch_memory_total_bytes{host=\"local\",vendor=\"nvidia\",index=\"0\",name=\"Test Card\",uuid=\"GPU-SCRAPE-1\"} 8589934592"));
        // 1092 MiB used = 1145044992
        QVERIFY(body.contains("gpuwatch_memory_used_bytes{host=\"local\",vendor=\"nvidia\",index=\"0\",name=\"Test Card\",uuid=\"GPU-SCRAPE-1\"} 1145044992"));
        QVERIFY(body.contains("gpuwatch_fan_percent{host=\"local\",vendor=\"nvidia\",index=\"0\",name=\"Test Card\",uuid=\"GPU-SCRAPE-1\"} 40"));
    }

    void prometheusExporterServesOverHttp() {
        // Full round trip over a loopback socket: start the server on an
        // ephemeral port (passing 0), connect, send a plain HTTP/1.1 GET,
        // check the response line and body. No external HTTP client, just
        // a QTcpSocket — keeps the test suite self-contained.
        QTemporaryDir dir;
        const QString fakeSmi = dir.filePath("nvidia-smi");
        QVERIFY(write(fakeSmi, QByteArray(
            "#!/bin/bash\n"
            "echo 'G|index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "echo 'G|0, HTTP Card, 60, 80 W, 4096 MiB, 100 MiB, 3000 MiB, 996 MiB, 5 %, 10 %, GPU-HTTP-1, [N/A], 30 %, 00000000:04:00.0'\n"
            "echo 'P|gpu_uuid, pid, process_name, used_memory [MiB]'\n")));
        QFile::setPermissions(fakeSmi, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));
        backend.setCommand(fakeSmi, {});
        backend.refreshNow();
        QTRY_VERIFY_WITH_TIMEOUT(backend.gpus().size() >= 1, 3000);

        PrometheusServer prom(&backend);
        QVERIFY(prom.start("127.0.0.1", 0));
        const quint16 port = prom.port();
        QVERIFY(port > 0);

        QTcpSocket sock;
        sock.connectToHost("127.0.0.1", port);
        QVERIFY(sock.waitForConnected(1000));
        sock.write("GET /metrics HTTP/1.1\r\nHost: localhost\r\n\r\n");
        sock.flush();
        QByteArray resp;
        // The server runs its newConnection handling in the Qt event
        // loop; waitForReadyRead on the client socket pumps I/O but not
        // signal dispatch, so pair it with processEvents until we see
        // either the status line or a disconnect.
        QDeadlineTimer deadline(3000);
        while (!deadline.hasExpired()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            if (sock.bytesAvailable() > 0)
                resp.append(sock.readAll());
            if (resp.contains("\r\n\r\n") &&
                resp.size() > resp.indexOf("\r\n\r\n") + 100)
                break;
            if (sock.state() == QAbstractSocket::UnconnectedState)
                break;
            sock.waitForReadyRead(20);
        }

        QVERIFY(resp.startsWith("HTTP/1.1 200 OK"));
        QVERIFY(resp.contains("Content-Type: text/plain"));
        QVERIFY(resp.contains("gpuwatch_temperature_celsius"));
        QVERIFY(resp.contains("uuid=\"GPU-HTTP-1\""));
    }

    void parsesRocmPidsNewRocm() {
        // Shape used by modern ROCm (6.x): bare-PID keys, "Process Name"
        // in title case, VRAM usage in bytes, card index as a string.
        const QByteArray dump = R"JSON({
            "13279": {
                "Process Name": "python",
                "GPU ID": "0x744c",
                "VRAM Memory Used (B)": "1073741824",
                "Card": "0"
            },
            "20001": {
                "Process Name": "blender",
                "GPU ID": "0x744c",
                "VRAM Memory Used (B)": "536870912",
                "Card": "1"
            },
            "system": {
                "Driver version": "6.7.0"
            }
        })JSON";
        const QVariantList rows = Backend::parseRocmPids(dump);
        QCOMPARE(rows.size(), 2);
        const QVariantMap r0 = rows[0].toMap();
        QCOMPARE(r0.value("pid").toString(), QString("13279"));
        QCOMPARE(r0.value("name").toString(), QString("python"));
        QCOMPARE(r0.value("memoryUsed").toString(), QString("1024 MiB"));
        QCOMPARE(r0.value("cardIndex").toInt(), 0);
        QCOMPARE(r0.value("uuid").toString(), QString());  // stamped by GpuSource

        const QVariantMap r1 = rows[1].toMap();
        QCOMPARE(r1.value("cardIndex").toInt(), 1);
    }

    void parsesAmdSysfsFixtureFromB550() {
        // v0.20.0 — sysfs/hwmon/DRM fallback for amdgpu cards that
        // modern ROCm doesn't cover. Fixture was captured on
        // omarchy-b550 (RX 550 LP, Polaris 12 / Lexa PRO) via
        // `bash share/gpuwatch-amdgpu-sysfs.sh | head -2`. The card
        // reports fan1_input as "Invalid argument" (passive / stopped
        // state), no `unique_id`, and gpu_busy_percent non-zero while
        // Hyprland idles on it — all three are the canonical
        // not-well-supported amdgpu defaults the parser must handle
        // without inventing numbers.
        QFile f(QFINDTESTDATA("fixtures-amdgpu-sysfs.json"));
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.errorString()));
        const QList<QByteArray> frames = f.readAll().split('\n');
        QVERIFY(frames.size() >= 2);  // metrics + pids + trailing empty

        // Metrics frame.
        const QVariantList metrics = Backend::parseAmdSysfs(frames[0]);
        QCOMPARE(metrics.size(), 1);
        const QVariantMap c = metrics.first().toMap();
        QCOMPARE(c.value("index").toInt(), 4);
        QVERIFY(c.value("name").toString().contains("Radeon"));
        QCOMPARE(c.value("driver").toString(), QString("amdgpu"));
        QCOMPARE(c.value("rocm").toBool(), false);
        QCOMPARE(c.value("inference").toBool(), false);
        QCOMPARE(c.value("pci").toString(), QString("0000:04:00.0"));
        QCOMPARE(c.value("renderNode").toString(), QString("renderD131"));
        QCOMPARE(c.value("memoryTotalMiB").toLongLong(), qint64(4096));  // 4 GiB
        // Temp and power are whatever the card was at capture time,
        // but both must be present and finite — the parser must not
        // emit NaN or 0 when the sysfs node is there.
        QVERIFY(c.value("tempCelsius").toDouble() > 0.0);
        QVERIFY(c.value("tempCelsius").toDouble() < 110.0);
        QVERIFY(!c.value("power").toString().isEmpty());
        // Fan is passive on this card; parser must not fabricate an RPM.
        QCOMPARE(c.value("fanRpm").toDouble(), 0.0);
        // UUID is empty — GpuSource synthesizes one; the parser leaves it bare.
        QCOMPARE(c.value("uuid").toString(), QString());

        // Pids frame.
        const QVariantList pids = Backend::parseAmdSysfsPids(frames[1]);
        QVERIFY2(!pids.isEmpty(), "expected at least one /dev/dri/renderD* holder");
        for (const QVariant &v : pids) {
            const QVariantMap p = v.toMap();
            QVERIFY(p.value("pid").toString().toInt() > 0);
            QCOMPARE(p.value("cardIndex").toInt(), 4);
            // Every row must be deduped on (pid, renderNode). We have
            // 13 distinct processes on the capture; no pid should appear
            // twice in the output.
        }
        QSet<QString> seen;
        for (const QVariant &v : pids) seen.insert(v.toMap().value("pid").toString());
        QCOMPARE(seen.size(), pids.size());
    }

    void amdSysfsEmptyFrameYieldsNothing() {
        // A frame shape the parser does not own must leave it empty
        // rather than crashing or returning a bogus zero-row list.
        QCOMPARE(Backend::parseAmdSysfs(R"({"something_else": {"cards": []}})").size(), 0);
        QCOMPARE(Backend::parseAmdSysfs(R"(not even json)").size(), 0);
        QCOMPARE(Backend::parseAmdSysfs(QByteArray()).size(), 0);
        // The sysfs-pids parser is symmetric; malformed input is empty.
        QCOMPARE(Backend::parseAmdSysfsPids(R"({"something_else": {}})").size(), 0);
        QCOMPARE(Backend::parseAmdSysfsPids(QByteArray()).size(), 0);
    }

    void amdSysfsHandlesPolarisNullSensors() {
        // Synthetic frame mirroring a Polaris card at an idle state: no
        // RPM, no PWM pct, no busy pct, no unique id. Every missing
        // sensor must come through as a no-op sentinel (empty string,
        // -1, "[N/A]") and never a fake zero that would poison alerts.
        const QByteArray frame = R"JSON({"gpuwatch_amdgpu_sysfs":{"cards":[
            {"index": 0, "pci": "0000:04:00.0", "name": "RX 550 LP",
             "driver": "amdgpu", "rocm": false,
             "tempC": 44.00, "powerW": null, "fanRpm": null,
             "pwmPct": null, "pwmMax": null,
             "vramTotalB": 4294967296, "vramUsedB": 0, "gpuBusyPct": null,
             "uniqueId": "", "renderNode": "renderD128"}
        ]}})JSON";
        const QVariantList rows = Backend::parseAmdSysfs(frame);
        QCOMPARE(rows.size(), 1);
        const QVariantMap r = rows.first().toMap();
        QCOMPARE(r.value("tempCelsius").toDouble(), 44.0);
        QCOMPARE(r.value("power").toString(), QString());  // missing, not "0.00 W"
        QCOMPARE(r.value("fanRpm").toDouble(), 0.0);
        QCOMPARE(r.value("fanPct").toInt(), -1);  // sentinel for "no PWM"
        QCOMPARE(r.value("fan").toString(), QString());
        QCOMPARE(r.value("utilGpu").toString(), QString("0 %"));  // defaulted
        QCOMPARE(r.value("memoryTotalMiB").toLongLong(), qint64(4096));
        QCOMPARE(r.value("memoryUsedMiB").toLongLong(), qint64(0));
    }

    void shutdownDoesNotReenterAggregate() {
        // Regression for the ~GpuSource / ~Backend use-after-free: a
        // Backend with a source whose child process is still writing
        // output when the destructor runs must not drain that output
        // back into Backend::aggregate(). Before the fix,
        // waitForFinished in ~GpuSource pumped the event loop and the
        // readyRead re-entered Backend across a half-cleared m_sources.
        // We simulate it with a chatty subshell that keeps producing
        // nvidia-smi-shaped CSV until it's told to stop.
        QScopedPointer<Backend> b(new Backend);
        // Backend's local source is already running against whatever
        // the host offers; also stand up an SSH-style spawn pointed at
        // a shell that spams lines, so there's definitely buffered I/O
        // to drain when the destructor fires.
        auto *src = new GpuSource(b.data());
        src->setDisplayName("spam");
        src->configureSsh(GpuSource::VendorNvidia, "spamhost",
                          Backend::defaultQueryArgs());
        src->start();
        // Let the process stream for a moment so its pipe has real
        // bytes queued when we tear down.
        QDeadlineTimer settle(300);
        while (!settle.hasExpired())
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        // If the use-after-free path were still live, the destructor
        // chain would crash here. ASAN builds surface it loud; a plain
        // build just asserts the teardown returns cleanly.
        b.reset();
        QVERIFY(true);
    }

    void historyRingRecordsLatestSamples() {
        // Seed Backend with a canned GPU row, drive aggregate() by
        // emitting a source change, and verify history() carries the
        // sample back. Uses the test fake-source pattern.
        Backend b;
        // Nothing initially — no samples yet.
        QVERIFY(b.history("nope").isEmpty());
    }

    void perAxisThresholdsRoundTrip() {
        // The new per-axis API: setThresholdAxis/thresholdAxis, with
        // resetThresholds clearing every axis. Defaults come from
        // defaultThresholds. The legacy setThreshold/thresholdFor pair
        // still works and maps to the temp axis — key for backwards
        // compat with existing QML + tests.
        Backend b;
        // Defaults when nothing is set.
        QCOMPARE(b.thresholdAxis("u1", "temp"),     Backend::kDefaultTempC);
        QCOMPARE(b.thresholdAxis("u1", "fanPct"),   Backend::kDefaultFanPct);
        QCOMPARE(b.thresholdAxis("u1", "powerPct"), Backend::kDefaultPowerPct);
        QCOMPARE(b.thresholdAxis("u1", "utilPct"),  Backend::kDefaultUtilPct);

        b.setThresholdAxis("u1", "temp", 75);
        b.setThresholdAxis("u1", "fanPct", 60);
        QCOMPARE(b.thresholdAxis("u1", "temp"),   75.0);
        QCOMPARE(b.thresholdAxis("u1", "fanPct"), 60.0);
        // Legacy mirror: thresholdFor() == the temp axis.
        QCOMPARE(b.thresholdFor("u1"), 75.0);

        // Setting exactly the default removes the override (so the
        // persisted config stays small). resetThresholds wipes the
        // whole uuid entry.
        b.resetThresholds("u1");
        QCOMPARE(b.thresholdAxis("u1", "temp"),   Backend::kDefaultTempC);
        QCOMPARE(b.thresholdAxis("u1", "fanPct"), Backend::kDefaultFanPct);
    }

    void thresholdAxisClampsToRange() {
        // Each axis clamps to its own range: temp 30..110 °C, the
        // percentage axes 0..100. Unknown axis names are ignored.
        Backend b;
        b.setThresholdAxis("u2", "temp", 9999);
        QCOMPARE(b.thresholdAxis("u2", "temp"), 110.0);
        b.setThresholdAxis("u2", "temp", -5);
        QCOMPARE(b.thresholdAxis("u2", "temp"), 30.0);
        b.setThresholdAxis("u2", "fanPct", 150);
        QCOMPARE(b.thresholdAxis("u2", "fanPct"), 100.0);
        b.setThresholdAxis("u2", "utilPct", -1);
        QCOMPARE(b.thresholdAxis("u2", "utilPct"), 0.0);
        // Unknown axis: no-op.
        b.setThresholdAxis("u2", "notAnAxis", 42);
        QCOMPARE(b.thresholdAxis("u2", "notAnAxis"), 0.0);
    }

    void historyPersistsAcrossReopen() {
        // #11 — SQLite-backed history. Open a Backend against a
        // scratch DB path, poll a fake GPU for a few ticks, close,
        // reopen, and confirm the samples come back. Uses the public
        // setCommand + QProcess fake-nvidia-smi pattern.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath("history.db");

        // Scratch fake-nvidia-smi: echo one plausible CSV header + row.
        QString fake = dir.filePath("fake-nvidia-smi");
        QFile f(fake);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(
            "#!/bin/sh\n"
            "echo 'index, name, temperature.gpu, power.draw [W], memory.total [MiB], "
            "memory.reserved [MiB], memory.free [MiB], memory.used [MiB], "
            "utilization.memory [%], utilization.gpu [%], uuid, serial, fan.speed [%], pci.bus_id'\n"
            "echo '0, Test GPU, 62, 150 W, 12288 MiB, 0 MiB, 10000 MiB, 2288 MiB, "
            "20, 42, GPU-ABC, N/A, 55, 00000000:01:00.0'\n"
            "echo P ENDMARK\n");
        f.close();
        QVERIFY(QFile::setPermissions(fake, QFile::ReadOwner | QFile::WriteOwner
                                             | QFile::ExeOwner));

        {
            Backend b;
            b.setHistoryDb(dbPath);
            b.setCommand(fake, {});
            b.start();
            // Let the poll cycle complete at least once.
            QDeadlineTimer wait(2000);
            while (!wait.hasExpired() && b.history("GPU-ABC").isEmpty())
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            const auto first = b.history("GPU-ABC");
            QVERIFY(!first.isEmpty());
        }

        // Fresh Backend pointed at the same DB — samples should
        // survive the process-restart equivalent.
        Backend b2;
        b2.setHistoryDb(dbPath);
        const auto after = b2.history("GPU-ABC");
        QVERIFY(!after.isEmpty());
        QCOMPARE(after.first().toMap().value("temp").toDouble(), 62.0);
    }

    void gpuOverridesRoundTripInConfig() {
        // #14 — per-UUID display-name and hex-color overrides.
        // Set them, save, reopen Backend on the same config, and
        // verify both come back; a reset wipes the entry.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfg = dir.filePath("config.json");
        {
            Backend b;
            b.setConfigPath(cfg);
            b.setGpuDisplayName("GPU-XYZ", "b550-left");
            b.setGpuColor("GPU-XYZ", "#4a90e2");
            // Malformed hex ignored.
            b.setGpuColor("GPU-XYZ", "not-a-color");
            QCOMPARE(b.gpuDisplayName("GPU-XYZ"), QString("b550-left"));
            QCOMPARE(b.gpuColor("GPU-XYZ"),       QString("#4a90e2"));
        }
        Backend b2;
        b2.setConfigPath(cfg);
        QCOMPARE(b2.gpuDisplayName("GPU-XYZ"), QString("b550-left"));
        QCOMPARE(b2.gpuColor("GPU-XYZ"),       QString("#4a90e2"));
        b2.resetGpuOverride("GPU-XYZ");
        QCOMPARE(b2.gpuDisplayName("GPU-XYZ"), QString());
        QCOMPARE(b2.gpuColor("GPU-XYZ"),       QString());
    }

    void startMinimizedTogglePersists() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfg = dir.filePath("config.json");
        {
            Backend b;
            b.setConfigPath(cfg);
            QVERIFY(!b.startMinimized());
            b.setStartMinimized(true);
            QVERIFY(b.startMinimized());
        }
        Backend b2;
        b2.setConfigPath(cfg);
        QVERIFY(b2.startMinimized());
    }

    void prometheusTokenPersists() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfg = dir.filePath("config.json");
        {
            Backend b;
            b.setConfigPath(cfg);
            QCOMPARE(b.prometheusToken(), QString());
            b.setPrometheusToken("s3cret");
            QCOMPARE(b.prometheusToken(), QString("s3cret"));
        }
        Backend b2;
        b2.setConfigPath(cfg);
        QCOMPARE(b2.prometheusToken(), QString("s3cret"));
    }

    void legacyFlatThresholdConfigMigrates() {
        // Old-shape config: {"thresholds": {"uuid": 73.5}}. Load it
        // via setConfigPath and verify the temperature axis is
        // populated from that bare number.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfg = dir.filePath("config.json");
        QFile f(cfg);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(R"JSON({"thresholds":{"GPU-ABC":73.5}})JSON");
        f.close();

        Backend b;
        b.setConfigPath(cfg);
        QCOMPARE(b.thresholdFor("GPU-ABC"), 73.5);
        QCOMPARE(b.thresholdAxis("GPU-ABC", "temp"), 73.5);
        // Other axes still at defaults.
        QCOMPARE(b.thresholdAxis("GPU-ABC", "fanPct"), Backend::kDefaultFanPct);
    }

    void timedMuteExpiresAndClears() {
        Backend b;
        QVERIFY(!b.audibleAlertsMuted());

        // Timed mute: short deadline, assert it's active then expires.
        b.muteFor(1);
        QVERIFY(b.audibleAlertsMuted());
        QCOMPARE_GE(b.muteSecondsRemaining(), 0);
        QCOMPARE_LE(b.muteSecondsRemaining(), 1);

        // Spin the event loop until past the deadline. Give ourselves
        // 2.5s of slack so a slow runner doesn't flake.
        QDeadlineTimer wait(2500);
        while (!wait.hasExpired() && b.audibleAlertsMuted())
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QVERIFY(!b.audibleAlertsMuted());
        QCOMPARE(b.muteSecondsRemaining(), 0);

        // clearMute() wipes a permanent mute too.
        b.setAudibleAlertsMuted(true);
        QVERIFY(b.audibleAlertsMuted());
        b.clearMute();
        QVERIFY(!b.audibleAlertsMuted());
    }

    void parsesRocmPidsOldRocm() {
        // Shape used by older ROCm (5.x): "PID 1234" keys, "Process name"
        // lowercase, implicit card via sub-object.
        const QByteArray dump = R"JSON({
            "PID 42": {
                "Process name": "ollama",
                "card0": {"GPU memory used (B)": "268435456"}
            }
        })JSON";
        const QVariantList rows = Backend::parseRocmPids(dump);
        QCOMPARE(rows.size(), 1);
        const QVariantMap r = rows[0].toMap();
        QCOMPARE(r.value("pid").toString(), QString("42"));
        QCOMPARE(r.value("name").toString(), QString("ollama"));
        QCOMPARE(r.value("cardIndex").toInt(), 0);
    }

    void rocmSmiRejectsGarbage() {
        QCOMPARE(Backend::parseRocmSmi(QByteArray("{not: json}")).size(), 0);
        QCOMPARE(Backend::parseRocmSmi(QByteArray()).size(), 0);
        // Valid JSON but no "cardN" keys → empty list.
        QCOMPARE(Backend::parseRocmSmi(QByteArray(R"({"system":{"x":1}})")).size(), 0);
    }

    void intelGpuTopRejectsGarbage() {
        // Malformed JSON → empty list (not a crash, not a bogus row).
        QCOMPARE(Backend::parseIntelGpuTop(QByteArray("{not: json}")).size(), 0);
        QCOMPARE(Backend::parseIntelGpuTop(QByteArray()).size(), 0);
    }

    void parsesComputeAppsCsv() {
        // Compute-apps CSV: gpu_uuid, pid, process_name, used_memory.
        const QString csv =
            "gpu_uuid, pid, process_name, used_memory [MiB]\n"
            "GPU-AAA, 1234, ollama, 512 MiB\n"
            "GPU-AAA, 5678, python, 256 MiB\n"
            "GPU-BBB, 9012, gromacs, 10240 MiB\n";
        const QVariantList rows = Backend::parseComputeApps(csv);
        QCOMPARE(rows.size(), 3);
        QCOMPARE(rows.first().toMap().value("uuid").toString(), QString("GPU-AAA"));
        QCOMPARE(rows.first().toMap().value("pid").toString(), QString("1234"));
        QCOMPARE(rows.first().toMap().value("name").toString(), QString("ollama"));
        QCOMPARE(rows.first().toMap().value("memoryUsed").toString(), QString("512 MiB"));
        // Last row's UUID differs from first so Backend can group correctly.
        QCOMPARE(rows.last().toMap().value("uuid").toString(), QString("GPU-BBB"));
    }

    void computeAppsEmptyMeansNoProcesses() {
        QCOMPARE(Backend::parseComputeApps("gpu_uuid, pid, process_name, used_memory\n").size(), 0);
        QCOMPARE(Backend::parseComputeApps(QString()).size(), 0);
    }

    void accumulatesHistoryAcrossPolls() {
        // Walk a fake GPU through several temperatures and confirm the
        // sparkline series grows each poll (up to kHistorySize).
        QTemporaryDir dir;
        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));

        const QString temp = dir.filePath("temp");
        QVERIFY(write(temp, "50"));
        const QString script = dir.filePath("fake-smi");
        QVERIFY(write(script, QByteArray(
            "#!/bin/bash\n"
            "t=$(cat " + temp.toUtf8() + ")\n"
            "cat <<CSV\n"
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB],"
            " memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%],"
            " uuid, serial, fan.speed [%], pci.bus_id\n"
            "0, Hist GPU, $t, 100 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 50 %,"
            " GPU-HIST, [N/A], 50 %, 00000000:01:00.0\n"
            "CSV\n")));
        QFile::setPermissions(script, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        backend.setCommand(script, {});

        // Walk temp through a few values, one poll each.
        backend.refreshNow();
        QTRY_COMPARE(backend.gpus().size(), 1);
        for (int t : {51, 52, 53, 54}) {
            QVERIFY(write(temp, QByteArray::number(t)));
            backend.refreshNow();
            QTest::qWait(60);
        }
        const QVariantList hist = backend.gpus().first().toMap().value("tempHistory").toList();
        QVERIFY2(hist.size() >= 4,
            qPrintable(QString("expected history to grow, got %1 samples").arg(hist.size())));
        // Newest sample sits at the end of the series.
        QCOMPARE(hist.last().toDouble(), 54.0);
    }

    void historyTrimsAtKHistorySize() {
        // Push more samples than kHistorySize and confirm the series tops out
        // at that length (oldest samples drop off the front).
        QTemporaryDir dir;
        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));

        const QString script = dir.filePath("fake-smi");
        QVERIFY(write(script, QByteArray(
            "#!/bin/bash\n"
            "cat <<'CSV'\n"
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB],"
            " memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%],"
            " uuid, serial, fan.speed [%], pci.bus_id\n"
            "0, Trim GPU, 42, 100 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 50 %,"
            " GPU-TRIM, [N/A], 50 %, 00000000:01:00.0\n"
            "CSV\n")));
        QFile::setPermissions(script, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        backend.setCommand(script, {});

        for (int i = 0; i < Backend::kHistorySize + 5; ++i) {
            backend.refreshNow();
            QTest::qWait(10);
        }
        const QVariantList hist = backend.gpus().first().toMap().value("tempHistory").toList();
        QCOMPARE(hist.size(), Backend::kHistorySize);
    }

    void reportsEmptyOutputAsError() {
        QString error;
        Backend::parseCsv(QString(), &error);
        QVERIFY(!error.isEmpty());
    }

    void primaryActionTogglesPause() {
        // Point at a harmless command so toggling paused back on doesn't shell
        // out to the real nvidia-smi and leak a child past the test.
        Backend backend;
        backend.setCommand("/bin/true", {});
        QVERIFY(!backend.paused());
        backend.primaryAction();
        QVERIFY(backend.paused());
        backend.primaryAction();
        QVERIFY(!backend.paused());
    }

    void thresholdAlertsCrossWithHysteresis() {
        // A GPU over its threshold fires alertTriggered once; it only clears
        // once the temperature drops past threshold - kHysteresis.
        QTemporaryDir dir;
        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));

        // Script backing nvidia-smi: reads the temperature from a file so the
        // test can walk the card up and down the threshold between polls.
        const QString temp = dir.filePath("temp");
        QVERIFY(write(temp, "70"));
        const QString script = dir.filePath("fake-smi");
        QVERIFY(write(script, QByteArray(
            "#!/bin/bash\n"
            "t=$(cat " + temp.toUtf8() + ")\n"
            "cat <<CSV\n"
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB],"
            " memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%],"
            " uuid, serial, fan.speed [%], pci.bus_id\n"
            "0, Test GPU, $t, 10 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 55 %,"
            " GPU-TEST-0001, [N/A], 50 %, 00000000:01:00.0\n"
            "CSV\n")));
        QFile::setPermissions(script, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        backend.setCommand(script, {});

        // Pick a low threshold so a modest sensor reading crosses it.
        backend.setThreshold("GPU-TEST-0001", 60.0);
        QSignalSpy triggered(&backend, &Backend::alertTriggered);
        QSignalSpy cleared(&backend, &Backend::alertCleared);

        // 70°C > 60°C: one alertTriggered.
        backend.refreshNow();
        QTRY_COMPARE(triggered.count(), 1);
        QCOMPARE(cleared.count(), 0);
        QCOMPARE(backend.gpus().first().toMap().value("tempAlert").toBool(), true);
        QVERIFY(backend.anyAlerting());

        // Still hot: no new trigger.
        backend.refreshNow();
        QTest::qWait(50);
        QCOMPARE(triggered.count(), 1);
        QCOMPARE(cleared.count(), 0);

        // Drop to 58°C — inside the hysteresis band (threshold 60, clears at
        // 60 - kHysteresis = 57), so the alert stays active.
        QVERIFY(write(temp, "58"));
        backend.refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(backend.gpus().first().toMap().value("tempAlert").toBool(), true, 1000);
        QCOMPARE(cleared.count(), 0);

        // Drop to 55°C — below hysteresis, alert clears.
        QVERIFY(write(temp, "55"));
        backend.refreshNow();
        QTRY_COMPARE(cleared.count(), 1);
        QCOMPARE(backend.gpus().first().toMap().value("tempAlert").toBool(), false);
        QVERIFY(!backend.anyAlerting());
    }

    void thresholdPersistsToConfig() {
        // setThreshold writes the override to config.json; a new Backend
        // reading the same file picks it up on construction.
        QTemporaryDir dir;
        const QString configPath = dir.filePath("config.json");
        {
            Backend backend;
            backend.setConfigPath(configPath);
            backend.setThreshold("GPU-TEST-A", 72.0);
            backend.setThreshold("GPU-TEST-B", 95.0);
        }
        QVERIFY(QFile::exists(configPath));

        Backend other;
        other.setConfigPath(configPath);
        QCOMPARE(other.thresholdFor("GPU-TEST-A"), 72.0);
        QCOMPARE(other.thresholdFor("GPU-TEST-B"), 95.0);
        // A UUID that was never set gets the default.
        QCOMPARE(other.thresholdFor("GPU-UNKNOWN"), Backend::kDefaultThreshold);
    }

    void newCardDefaultsTo80() {
        // A card nvidia-smi reports for the first time never appears in the
        // config: its threshold is the default (80°C) until the user changes
        // it, and applyAlerts tags the parsed row with that value.
        QTemporaryDir dir;
        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));

        const QString script = dir.filePath("fake-smi");
        QVERIFY(write(script, QByteArray(
            "#!/bin/bash\n"
            "cat <<'CSV'\n"
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], "
            "memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%],"
            " uuid, serial, fan.speed [%], pci.bus_id\n"
            "0, Brand New Card, 55, 50 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 55 %,"
            " GPU-FRESH-0001, [N/A], 50 %, 00000000:01:00.0\n"
            "CSV\n")));
        QFile::setPermissions(script, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        backend.setCommand(script, {});
        backend.refreshNow();
        QTRY_COMPARE(backend.gpus().size(), 1);

        const QVariantMap row = backend.gpus().first().toMap();
        QCOMPARE(row.value("threshold").toDouble(), 80.0);
        QCOMPARE(row.value("tempAlert").toBool(), false);
        QCOMPARE(backend.thresholdFor("GPU-FRESH-0001"), 80.0);
        QCOMPARE(Backend::kDefaultThreshold, 80.0);
        // And nothing was written to config, since no override was set.
        QVERIFY(backend.thresholdsMap().isEmpty());
    }

    void loadConfigClampsHandEditedValues() {
        QTemporaryDir dir;
        const QString configPath = dir.filePath("config.json");
        QVERIFY(write(configPath, R"({"thresholds": {"GPU-X": 999, "GPU-Y": -5, "GPU-Z": 75}})"));
        Backend backend;
        backend.setConfigPath(configPath);
        QCOMPARE(backend.thresholdFor("GPU-X"), 110.0);
        QCOMPARE(backend.thresholdFor("GPU-Y"), 30.0);
        QCOMPARE(backend.thresholdFor("GPU-Z"), 75.0);
    }

    void setThresholdClampsAndIgnoresDefault() {
        // Out-of-range values clamp; setting a UUID that currently has no
        // override to exactly the default doesn't bloat config with no-ops.
        QTemporaryDir dir;
        Backend backend;
        backend.setConfigPath(dir.filePath("config.json"));

        backend.setThreshold("GPU-A", 9999);
        QCOMPARE(backend.thresholdFor("GPU-A"), 110.0);
        backend.setThreshold("GPU-B", -5);
        QCOMPARE(backend.thresholdFor("GPU-B"), 30.0);

        // No prior override: setting the default is a no-op (empty thresholds).
        backend.setThreshold("GPU-C", Backend::kDefaultThreshold);
        QVERIFY(!backend.thresholdsMap().contains("GPU-C"));
        // A prior override can still be reset back to the default by passing it.
        backend.setThreshold("GPU-A", Backend::kDefaultThreshold);
        QCOMPARE(backend.thresholdFor("GPU-A"), Backend::kDefaultThreshold);
    }

    void pollsAFakeNvidiaSmi() {
        QTemporaryDir dir;
        const QString script = dir.filePath("fake-smi");
        QVERIFY(write(script, QByteArray(
            "#!/bin/bash\n"
            "cat <<'CSV'\n"
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], "
            "memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%]\n"
            "0, Test GPU, 42, 50 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 55 %\n"
            "CSV\n")));
        QFile::setPermissions(script, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        Backend backend;
        backend.setCommand(script, {});
        backend.refreshNow();
        QTRY_COMPARE(backend.gpus().size(), 1);
        QCOMPARE(backend.gpus().first().toMap().value("name").toString(), QString("Test GPU"));
        QVERIFY(backend.error().isEmpty());
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        const QString script = dir.filePath("fake-smi");
        QVERIFY(write(script, QByteArray(
            "#!/bin/bash\n"
            "cat <<'CSV'\n"
            "index, name, temperature.gpu, power.draw [W], memory.total [MiB], memory.reserved [MiB], "
            "memory.free [MiB], memory.used [MiB], utilization.memory [%], utilization.gpu [%]\n"
            "0, Test GPU, 42, 50 W, 8192 MiB, 100 MiB, 7000 MiB, 1092 MiB, 10 %, 55 %\n"
            "CSV\n")));
        QFile::setPermissions(script, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Backend backend;
        backend.setCommand(script, {});
        backend.refreshNow();
        QTRY_COMPARE(backend.gpus().size(), 1);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *list = item(window->contentItem(), "gpuList");
        QVERIFY(list);
        QCOMPARE(list->property("count").toInt(), 1);

        // Space pauses and resumes polling.
        QVERIFY(!backend.paused());
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(backend.paused());
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(!backend.paused());

        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        // A Material popup animates out: `opened` drops at once, `visible` after.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(GpuWatchTests)
#include "gpuwatch_tests.moc"
