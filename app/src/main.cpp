#include "MainWindow.h"
#include "Theme.h"

#include <QApplication>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("TsEditSender"));
    QApplication::setApplicationName(QStringLiteral("TsEditSender"));
    QApplication::setApplicationVersion(QStringLiteral(TSE_VERSION));
    Theme::apply(app);
    MainWindow window;
    window.show();
    const QStringList arguments = QApplication::arguments().mid(1);
    if (!arguments.isEmpty())
        window.openPaths(arguments);
    return QApplication::exec();
}
