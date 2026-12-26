#pragma once

#include <csignal>
#include <curl/curl.h>
#include <libssh/libssh.h>

// The plan's rule 9: libssh and libcurl are set up once for the process,
// first thing in main() before any thread starts, and SIGPIPE is ignored,
// so a write to a dropped connection fails instead of ending Airlift.
struct ProcessSetup {
    ProcessSetup() {
        std::signal(SIGPIPE, SIG_IGN);
        ssh_init();
        curl_global_init(CURL_GLOBAL_DEFAULT);
    }
    ~ProcessSetup() {
        curl_global_cleanup();
        ssh_finalize();
    }
    ProcessSetup(const ProcessSetup &) = delete;
    ProcessSetup &operator=(const ProcessSetup &) = delete;
};
