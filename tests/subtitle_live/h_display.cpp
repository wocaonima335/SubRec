// O8: the live line (floating bar) must follow every final while partials are off (L1).
#include "h_test_support.h"

namespace {
void l1_each_final()
{
    Rig r;
    r.merger.onPartial(partial(1));
    r.merger.onLevelChanged(DegradeLevel::L1FinalOnly);
    r.merger.onFinal(final(1, 0, 4000));
    auto shown = r.merger.current();
    CHECK(shown && shown->id == 1 && !shown->confirmedText.empty());
    // No partial for sentence 2 arrives at L1; its final alone must replace the line.
    r.merger.onFinal(final(2, 4000, 6000, "世界。"));
    shown = r.merger.current();
    CHECK(shown && shown->id == 2 && !shown->confirmedText.empty() && shown->tentativeText.empty());
    r.merger.onFinal(final(3, 6000, 8000, "再见。"));
    shown = r.merger.current();
    CHECK(shown && shown->id == 3);
}

void newer_display_kept()
{
    Rig r;
    r.merger.onPartial(partial(2));
    r.merger.onFinal(final(1, 0, 1000));   // An older sentence never replaces a newer live line.
    const auto shown = r.merger.current();
    CHECK(shown && shown->id == 2);
}

void own_final()
{
    Rig r;
    r.merger.onPartial(partial(1));
    r.merger.onFinal(final(1, 0, 4000));
    const auto shown = r.merger.current();
    CHECK(shown && shown->id == 1 && shown->tentativeText.empty() && !shown->confirmedText.empty());
}
} // namespace

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "l1_each_final") l1_each_final();
        else if (name == "newer_display_kept") newer_display_kept();
        else if (name == "own_final") own_final();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
