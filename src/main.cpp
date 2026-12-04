// Copyright (C) 2024-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "common/treelandlogging.h"
#include "dconfig/dconfigmanager.h"
#include "core/treeland.h"
#include "core/treelandinit.h"
#include "utils/cmdline.h"

#include <wrenderhelper.h>

#include <wlr_all.h>

#include <DLog>
#include <QGuiApplication>
#include <QList>
#include <QQuickWindow>

#include <systemd/sd-journal.h>

#include <memory>

WAYLIB_SERVER_USE_NAMESPACE

namespace {

const char *rendererBackendName(QSGRendererInterface::GraphicsApi api)
{
    switch (api) {
    case QSGRendererInterface::Vulkan:
        return "vulkan";
    case QSGRendererInterface::OpenGL:
        return "gles2";
    case QSGRendererInterface::Software:
        return "pixman";
    default:
        return "unknown";
    }
}

QString versionString(quint32 version)
{
    return QStringLiteral("%1.%2.%3")
        .arg((version >> 22) & 0x7f)
        .arg((version >> 12) & 0x3ff)
        .arg(version & 0xfff);
}

void reportRendererBackend()
{
    const auto &info = WRenderHelper::rendererBackendInfo();
    auto qmlApi = QQuickWindow::graphicsApi();
    // QQuickWindow::graphicsApi() reports the QRhi API and deliberately does
    // not account for the separate "software" scene graph backend selected by
    // QQuickWindow::setGraphicsApi(QSGRendererInterface::Software).
    if (QQuickWindow::sceneGraphBackend() == QLatin1String("software"))
        qmlApi = QSGRendererInterface::Software;
    const QByteArray backend = rendererBackendName(info.api);
    const QByteArray qmlBackend = rendererBackendName(qmlApi);

    QString message = QStringLiteral("renderer backend: %1")
                          .arg(QString::fromLatin1(backend));
    if (info.userSpecified) {
        message += QStringLiteral(" (user-specified");
        if (!info.requestedBackend.isEmpty())
            message += QStringLiteral(" %1").arg(QString::fromLatin1(info.requestedBackend));
        message += QLatin1Char(')');
    } else {
        message += QStringLiteral(" (auto)");
    }

    if (info.api == QSGRendererInterface::Vulkan && !info.deviceName.isEmpty()) {
        message += QStringLiteral("; device=\"%1\"; api=%2; driver=0x%3")
                       .arg(info.deviceName,
                            versionString(info.apiVersion),
                            QString::number(info.driverVersion, 16));
    }
    if (!info.reason.isEmpty())
        message += QStringLiteral("; reason=%1").arg(info.reason);
    message += QStringLiteral("; qml-rhi=%1").arg(QString::fromLatin1(qmlBackend));
    if (qmlApi != info.api) {
        message += QStringLiteral(" (mismatch)");
        qCCritical(lcTlCore).noquote() << message;
    }

    QList<QByteArray> fields {
        "MESSAGE=" + message.toUtf8(),
        QByteArrayLiteral("PRIORITY=6"),
        "TREELAND_RENDERER=" + backend,
        info.userSpecified ? QByteArrayLiteral("TREELAND_RENDERER_MODE=user")
                           : QByteArrayLiteral("TREELAND_RENDERER_MODE=auto"),
        "TREELAND_RENDERER_REASON=" + info.reason.toUtf8(),
    };
    if (info.api == QSGRendererInterface::Vulkan && !info.deviceName.isEmpty()) {
        fields.append("TREELAND_VULKAN_DEVICE=" + info.deviceName.toUtf8());
        fields.append("TREELAND_VULKAN_API=" + versionString(info.apiVersion).toUtf8());
    }
    QList<iovec> entries;
    entries.reserve(fields.size());
    for (auto &field : fields)
        entries.append(iovec { field.data(), size_t(field.size()) });
    if (sd_journal_sendv(entries.constData(), entries.size()) < 0) {
        qCInfo(lcTlCore).noquote() << message;
    }

    if (CmdLine::ref().consoleLog())
        qCInfo(lcTlCore).noquote() << message;
}

} // namespace

int main(int argc, char *argv[])
{
    auto application = Treeland::preInit(argc, argv);

#ifdef QT_DEBUG
    DLogManager::registerConsoleAppender();
#endif
    CmdLine::ref();
#ifndef QT_DEBUG
    if (CmdLine::ref().consoleLog())
        DLogManager::registerConsoleAppender();
#endif
    DLogManager::registerJournalAppender();

    Treeland::postInit();

    if (CmdLine::ref().tryExec())
        return 0;

    reportRendererBackend();

    Q_ASSERT(waylib_buffer_get_count() == 0);

    int quitCode = 0;
    {
        DConfigManager dConfigManager(application.get());
        std::unique_ptr<Treeland::Treeland> treeland;

        auto startTreeland = [&treeland] {
            if (!treeland) {
                qCInfo(lcTlConfig) << "DConfig initialization completed; starting Treeland";
                treeland = std::make_unique<Treeland::Treeland>();
            }
        };

        QObject::connect(&dConfigManager,
                         &DConfigManager::initializeSucceed,
                         application.get(),
                         startTreeland);
        QObject::connect(&dConfigManager,
                         &DConfigManager::initializeFailed,
                         application.get(),
                         [application = application.get()] {
                             qCCritical(lcTlCore)
                                 << "Global DConfig initialization failed; aborting Treeland startup.";
                             application->exit(1);
                         });

        if (dConfigManager.isInitializeFailed()) {
            qCCritical(lcTlCore)
                << "Global DConfig initialization failed before the event loop started.";
            quitCode = 1;
        } else {
            if (dConfigManager.isInitializeSucceeded()) {
                startTreeland();
            } else {
                qCInfo(lcTlConfig) << "Waiting for global DConfig initialization before starting Treeland";
            }

            quitCode = application->exec();
        }
    }
    Q_ASSERT(waylib_buffer_get_count() == 0);

    return quitCode;
}
