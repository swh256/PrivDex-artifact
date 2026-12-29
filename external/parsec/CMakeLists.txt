# parsec, two-server secret-sharing primitives. Included by the top-level
# CMakeLists.txt, which finds the packages used here first.

# PARSEC_HAS_TBB inserts a value into the enum Conf::PoolT, so the library and
# every file that includes its headers must agree on it. The definition is
# therefore PUBLIC on the target. Off by default: the experiments run each
# server single-threaded.
option(PARSEC_WITH_TBB "Add parsec's optional oneTBB thread pool" OFF)

file(GLOB_RECURSE PARSEC_SOURCES CONFIGURE_DEPENDS primitives/src/*.cpp)
add_library(parsec STATIC ${PARSEC_SOURCES})

# parsec is C++17 with compiler extensions; PrivDex itself is C++20.
set_target_properties(parsec PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS ON)

target_include_directories(parsec PRIVATE primitives/include)
target_include_directories(parsec SYSTEM INTERFACE primitives/include)
target_link_libraries(parsec PUBLIC
    MPI::MPI_CXX
    OpenSSL::SSL
    OpenSSL::Crypto
    Boost::boost
    Boost::program_options
    Threads::Threads)

if(PARSEC_WITH_TBB)
    find_package(TBB CONFIG REQUIRED)
    target_link_libraries(parsec PUBLIC TBB::tbb)
    target_compile_definitions(parsec PUBLIC PARSEC_HAS_TBB)
endif()
