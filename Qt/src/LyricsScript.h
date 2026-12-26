#pragma once
#include <QJsonObject>
#include <QString>

namespace LyricsScript {
enum class Mode { Original, Simplified, Traditional };

Mode modeFromPreference(const QString &value);
QString convertText(const QString &text, Mode mode);
QJsonObject convertDocument(const QJsonObject &document, Mode mode);

// Clears failure state for both directions and returns true if either
// direction had failed. warned state is preserved; a later preference
// switch can retry loading.
bool resetFailedLoads();
}
