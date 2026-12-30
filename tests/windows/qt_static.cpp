// Exercise a real static Qt runtime, including platform registration before main.
#include <QtCore/QTimer>
#include <QtCore/QtPlugin>
#include <QtGui/QImage>
#include <QtGui/QPainter>
#include <QtWidgets/QApplication>
#include <QtWidgets/QPushButton>
#include <stdexcept>

Q_IMPORT_PLUGIN(QWindowsIntegrationPlugin)

static const QString title = QStringLiteral("LCB").repeated(3);

static void check_painting() {
    QImage frame(96, 64, QImage::Format_RGB32);
    frame.fill(Qt::black);
    QPainter painter(&frame);
    painter.fillRect(7, 9, 30, 30, Qt::cyan);
    painter.end();
    if (frame.pixelColor(25, 16) != Qt::cyan || frame.pixelColor(38, 42) != Qt::black)
        throw std::runtime_error("painting");
    throw std::runtime_error("painted");
}

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    if (title.size() != 9 || app.platformName() != "windows") return 2;
    QPushButton button(title);
    QObject::connect(&button, &QPushButton::clicked, &app, [&] {
        try {
            check_painting();
        } catch (const std::runtime_error &e) {
            app.exit(QByteArray(e.what()) == "painted" ? 0 : 3);
        }
    });
    QTimer::singleShot(0, &button, &QPushButton::click);
    QTimer::singleShot(5000, &app, [&] { app.exit(4); });
    return app.exec();
}
