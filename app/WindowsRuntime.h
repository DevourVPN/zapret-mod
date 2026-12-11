#pragma once

#include <QString>

namespace devour::app {

QString prepareWindowsUserBundle(const QString& dataDirectory);
QString verifiedWindowsSystemBundle();
bool installWindowsSystemBundle();

} // namespace devour::app
