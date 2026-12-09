#pragma once

#include <QString>

namespace capture::test {

struct AutoTestUiDecision {
    bool useNewUi;
    bool warnUnavailable;
};

// The caller enables this policy only in SUBREC_HAS_SUBTITLE builds (COD-10,
// plan B). Other builds retain their original selection. Do not normalize the
// opt-in: only the exact value "new" changes AutoTest's old-UI default.
inline AutoTestUiDecision decideAutoTestUi(bool autoTestMode, bool newUiAvailable,
                                         bool forceOldUi, const QString &requestedUi)
{
    if (forceOldUi)
        return {false, false};
    if (!autoTestMode)
        return {newUiAvailable, false};
    const bool requested = requestedUi == QLatin1String("new");
    return {requested && newUiAvailable, requested && !newUiAvailable};
}

} // namespace capture::test
