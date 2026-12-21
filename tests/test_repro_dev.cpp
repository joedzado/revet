// A known `revet dev` bug. The watcher is private to dev.cpp, so this program compiles that file into itself.
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <thread>

#include "../cli/dev.cpp" // NOLINT(bugprone-suspicious-include)

TEST_CASE("dev: an upload does not count as a source change", "[repro][!shouldfail]") {
    auto dir = (std::filesystem::temp_directory_path() / "revet_repro_dev_XXXXXX").string();
    REQUIRE(::mkdtemp(dir.data()) != nullptr);
    const auto home = std::filesystem::current_path();
    std::filesystem::current_path(dir);
    std::filesystem::create_directories("app/uploads/avatar/incoming"); // the generator's default place
    std::vector<std::string> changed;
    {
        revet::cli::Watcher watcher;
        std::ofstream("app/uploads/avatar/incoming/me.png") << "png";
        watcher.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(700)); // it scans every 250 ms
        changed = watcher.take();
    }
    std::filesystem::current_path(home);
    std::filesystem::remove_all(dir);
    CAPTURE(changed);
    CHECK(changed.empty()); // anything here rebuilds and restarts the server
}
