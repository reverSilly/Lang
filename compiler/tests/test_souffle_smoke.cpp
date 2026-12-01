#include <cassert>
#include <iostream>
#include <memory>

#if defined(LANG_HAS_SOUFFLE)
#include <souffle/SouffleInterface.h>
#endif

int main() {
#if !defined(LANG_HAS_SOUFFLE)
    std::cout << "Souffle smoke test skipped (Souffle disabled build)." << std::endl;
    return 0;
#else
    std::unique_ptr<souffle::SouffleProgram> prog(
        souffle::ProgramFactory::newInstance("lang_static_analysis"));
    assert(prog != nullptr);

    souffle::Relation* edge = prog->getRelation("edge");
    souffle::Relation* reach = prog->getRelation("reach");
    assert(edge != nullptr);
    assert(reach != nullptr);

    {
        souffle::tuple t1(edge);
        t1 << souffle::RamSigned(1) << souffle::RamSigned(2);
        edge->insert(t1);

        souffle::tuple t2(edge);
        t2 << souffle::RamSigned(2) << souffle::RamSigned(3);
        edge->insert(t2);
    }

    prog->run();

    assert(reach->size() == 3);
    souffle::tuple q13(reach);
    q13 << souffle::RamSigned(1) << souffle::RamSigned(3);
    assert(reach->contains(q13));

    souffle::tuple q31(reach);
    q31 << souffle::RamSigned(3) << souffle::RamSigned(1);
    assert(!reach->contains(q31));

    std::cout << "All Souffle smoke tests passed!" << std::endl;
    return 0;
#endif
}
