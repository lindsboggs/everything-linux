// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QIcon>
#include <iostream>

#include "AppController.h"
#include "SingleInstanceServer.h"
#include "Version.h"

int main(int argc, char* argv[]) {
    // Qt application object: required for widgets, event processing, and app-wide state.
    QApplication app(argc, argv);

    // Basic metadata used by Qt features such as settings and platform integration.
    QApplication::setApplicationName(QStringLiteral("Everything"));
    QApplication::setOrganizationName(QStringLiteral("Reikooters"));
    QApplication::setApplicationVersion(QString::fromLatin1(KerythingVersion::DisplayVersion));

    // This must match the .desktop filename exactly
    QApplication::setDesktopFileName(QStringLiteral("everything"));

    // Set window icon
    QApplication::setWindowIcon(QIcon::fromTheme(QStringLiteral("everything")));

    // Launch arguments: everything [-s QUERY] [-p DIR].
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Instant filename search."));
    const QCommandLineOption helpOption = parser.addHelpOption();
    const QCommandLineOption versionOption = parser.addVersionOption();
    const QCommandLineOption searchOption(
        {QStringLiteral("s"), QStringLiteral("search")},
        QStringLiteral("Open a window searching for <query>."), QStringLiteral("query"));
    const QCommandLineOption pathOption(
        {QStringLiteral("p"), QStringLiteral("path")},
        QStringLiteral("Open a window searching inside folder <dir>."), QStringLiteral("dir"));
    parser.addOption(searchOption);
    parser.addOption(pathOption);
    if (!parser.parse(app.arguments())) {
        // Unknown arguments never stop a launch; the known ones still apply.
        std::cerr << qPrintable(parser.errorText()) << '\n';
    }
    if (parser.isSet(helpOption) || parser.isSet(QStringLiteral("help-all"))) {
        std::cout << qPrintable(parser.helpText());
        return 0;
    }
    if (parser.isSet(versionOption)) {
        std::cout << qPrintable(QApplication::applicationName()) << ' '
                  << qPrintable(QApplication::applicationVersion()) << '\n';
        return 0;
    }
    const QString initialSearchQuery = LaunchArguments::initialSearchQuery(
        parser.value(searchOption), parser.value(pathOption));

    // Central coordinator for startup, windows, and single-instance handling.
    AppController controller(app);

    // If this process is not the primary instance and successfully notified the
    // already-running instance, it should exit immediately.
    if (!controller.start(initialSearchQuery)) {
        return 0;
    }

    // Start Qt's event loop. This keeps the application alive until it quits.
    return app.exec();
}