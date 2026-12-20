// reads "class<TAB>title<TAB>pid" lines
#include "labels.hpp"
#include <array>
#include <iostream>
int main(int, char** a) {
    labels::CRules r(a[1]);
    for (auto& e : r.refresh()) std::cout << "ERROR " << e << "\n";
    for (std::string l; std::getline(std::cin, l);) {
        std::istringstream in(l); std::string c, t, p;
        std::getline(in, c, '\t'); std::getline(in, t, '\t'); std::getline(in, p);
        auto x = r.label(c, t, p.empty() ? 0 : std::stoi(p));
        std::cout << "[" << x.top << "]  [" << x.sub << "]" << (x.badge.empty() ? "" : "  (" + x.badge + ")") << (std::array{"", "  working", "  ready", "  needs you", "  failed"})[x.state] << "\n";
    }
}
