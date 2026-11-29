#include "version_check.h"
#include "iftk_version_check.h"

namespace version_check {

void Begin() { iftk::Begin("chasemaker", "ChaseMaker"); }

Line Get() {
    const iftk::Status s = iftk::Get();
    Line l;
    l.text = s.line;
    l.level = s.level == iftk::Level::Alert ? Level::Alert
            : s.level == iftk::Level::Warn  ? Level::Warn
                                            : Level::Quiet;
    return l;
}

void Shutdown() { iftk::Shutdown(); }

}  // namespace version_check
