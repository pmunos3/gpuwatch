#ifndef GPUWATCH_PROMETHEUS_H
#define GPUWATCH_PROMETHEUS_H

#include <QObject>
#include <QString>
#include <QTcpServer>

class Backend;
class QTcpSocket;

// Minimal Prometheus-scrape endpoint. Listens on <listen>:<port> (default
// 127.0.0.1:9877) and answers GET /metrics with a text/plain body in the
// exposition format at
// https://prometheus.io/docs/instrumenting/exposition_formats/.
//
// We don't pull in Qt6HttpServer: our endpoint surface is a single route,
// no auth, no keep-alive, no TLS — hand-rolling an HTTP/1.1 single-shot
// reply on top of QTcpServer is 100 lines and saves a module dependency
// that would also need to be bundled into the AppImage.
//
// The server reads Backend::gpus() on each request, so metrics are always
// as fresh as the last poll (one second at the default cadence). No
// buffering, no histories — Prometheus does all that itself.
class PrometheusServer : public QObject {
    Q_OBJECT
public:
    explicit PrometheusServer(Backend *backend, QObject *parent = nullptr);

    // Start listening. Returns true on success; false (with stderr log) if
    // the bind fails (port already in use, listen address invalid, etc.)
    // — the caller logs and keeps the rest of the app running.
    bool start(const QString &listen, quint16 port);

    quint16 port() const { return m_port; }
    QString listen() const { return m_listen; }
    bool isRunning() const { return m_server.isListening(); }

    // Walks Backend::gpus() and formats one Prometheus-text-exposition body.
    // Labels: host, vendor, index, name, uuid. Metrics: temp, power, util,
    // mem_used_bytes, mem_total_bytes, fan_percent. Public so the test
    // suite can exercise it without standing up a TCP listener.
    QByteArray renderMetrics() const;

    // v0.22.0 — single-page HTML dashboard served at /. Self-contained
    // (no CDN, no external fonts), polls /data every 1s via fetch, draws
    // one card per GPU with bars for GPU util, mem, temp, fan, power.
    // Intended as a read-only mirror of the Qt window for a phone,
    // tablet, or any machine on the tailnet; the Qt tray app stays
    // authoritative and the only path to edit thresholds or colors.
    QByteArray renderIndexHtml() const;

    // JSON mirror of Backend::gpus() for the dashboard to poll. Kept
    // separate from /metrics so Prometheus's scrape stays unchanged.
    QByteArray renderDataJson() const;

private slots:
    void onNewConnection();

private:
    // Build and send the HTTP reply for one fully-received request header
    // block. Called from the per-socket readyRead slot once "\r\n\r\n"
    // has arrived; everything here is non-blocking so browser polling at
    // 300 ms cannot livelock the Qt event loop.
    void processRequest(QTcpSocket *sock, const QByteArray &headerBlock);

    Backend *m_backend;
    QTcpServer m_server;
    QString m_listen;
    quint16 m_port = 0;
};

#endif
