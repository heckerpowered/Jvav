#pragma once

#include <string>
#include <utility>
#include <fast_io.h>

#ifdef _WIN32
#include <boost/nowide/iostream.hpp>
#endif

namespace mamba::console {
#ifdef _WIN32
    // Nowide writes UTF-16 to a Windows console and keeps redirected text in UTF-8.
    // Binary compiler output goes directly to fast_io::out() and never comes here.
    template<typename... Args>
    void perrln(Args&&... args) {
        boost::nowide::cerr << fast_io::concatln_std(std::forward<Args>(args)...);
    }

    template<typename... Args>
    void println(Args&&... args) {
        boost::nowide::cout << fast_io::concatln_std(std::forward<Args>(args)...);
    }
#else
    using fast_io::io::perrln;
    using fast_io::io::println;
#endif
}
