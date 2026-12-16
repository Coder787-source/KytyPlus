#pragma once

#include <QByteArray>
#include <QString>

namespace AstroTiming {

bool Matches(const QString& title, const QString& version, const QString& executable);
QByteArray MakePlan(const QByteArray& source);
// First use may fetch the pinned community patch. A missing or invalid plan is nonfatal.
QString FindOrPrepare();

} // namespace AstroTiming
