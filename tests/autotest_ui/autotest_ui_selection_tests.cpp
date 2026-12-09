#include "capture/autotest_ui_policy.h"

#include <cstdio>

int main()
{
    struct Input {
        const char *value;
        bool requestsNew;
    };
    // nullptr represents an unset environment variable; empty and unknown
    // values must retain exactly the old AutoTest default.
    const Input inputs[] = {
        {nullptr, false}, {"", false}, {"old", false}, {"new", true},
        {"other", false}, {"NEW", false}, {" new ", false}, {"\t", false}
    };
    int failures = 0;
    int cases = 0;
    for (const auto &input : inputs) {
        for (bool autoTest : {false, true}) {
            for (bool available : {false, true}) {
                for (bool forceOld : {false, true}) {
                    const auto decision = capture::test::decideAutoTestUi(
                        autoTest, available, forceOld, QString::fromUtf8(input.value));
                    bool expectedNew = false;
                    bool expectedWarning = false;
                    if (!forceOld) {
                        if (!autoTest)
                            expectedNew = available;
                        else if (input.requestsNew) {
                            expectedNew = available;
                            expectedWarning = !available;
                        }
                    }
                    ++cases;
                    if (decision.useNewUi != expectedNew
                        || decision.warnUnavailable != expectedWarning) {
                        ++failures;
                        std::fprintf(stderr, "FAIL value=%s autotest=%d available=%d old=%d\n",
                            input.value ? input.value : "<unset>", autoTest, available, forceOld);
                    }
                }
            }
        }
    }
    std::printf("AutoTest UI selection: %d cases, %d failures\n", cases, failures);
    return failures ? 1 : 0;
}
