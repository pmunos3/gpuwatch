#ifndef GPUWATCH_PROMETHEUS_H
#define GPUWATCH_PROMETHEUS_H

#include <QObject>
#include <QString>
#include <QTcpServer>

class Backend;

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

private slots:
    void onNewConnection();

private:
    Backend *m_backend;
    QTcpServer m_server;
    QString m_listen;
    quint16 m_port = 0;
};

#endif
