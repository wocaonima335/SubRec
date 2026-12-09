#pragma once

#include <QObject>
#include <QString>
#include <QVariant>

namespace capture::test {

// QML's untyped function arguments are QVariant in the meta-object. Keep the
// old scenario calls intact; only the opted-in new UI uses this adapter.
inline bool invokeAutoTestPage(QObject *root, int index, const QString &title)
{
    return root && QMetaObject::invokeMethod(root, "handleSettingItemClick",
        Qt::DirectConnection, Q_ARG(QVariant, QVariant(index)),
        Q_ARG(QVariant, QVariant(title)));
}

} // namespace capture::test
