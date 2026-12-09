#pragma once

#include <QString>

class QWidget;
struct Configuration;

namespace DlssInstaller {
// Empty means use the normal NGX discovery path, including the linear fallback.
QString Prepare(const Configuration& configuration, const QString& executable, QWidget* parent);
}
