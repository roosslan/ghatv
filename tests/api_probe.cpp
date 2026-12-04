#include "github.h"
#include "poller.h"
#include <curl/curl.h>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

void require(bool ok, const std::string &message)
{
    if (!ok) throw std::runtime_error(message);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    try
    {
        GitHub gh("test-token", argv[1]);
        const std::string mode = argv[2];
        std::string err;
        bool changed = false;
        if (mode == "pagination")
        {
            std::vector<PullRequest> pulls;
            for (int i = 0; i < 2; ++i)
            {
                require(gh.listPulls("o/r", pulls, changed, err), err);
                require(changed && pulls.size() == 2, "missing PR page");
                require(pulls[1].title == (i ? "updated" : "second"), "cached first page hid changed second page");
            }
            std::vector<Issue> issues;
            require(gh.listIssues("o/r", issues, changed, err), err);
            require(issues.size() == 1 && issues[0].number == 2, "PR-only page hid next issue page");
            require(gh.searchIssues("is:issue author:someone & label:a+b", issues, changed, err), err);
            require(issues.size() == 2, "missing search page");
        }
        else if (mode == "partial")
        {
            std::vector<PullRequest> pulls(1);
            pulls[0].title = "old";
            require(!gh.listPulls("o/r", pulls, changed, err), "page two error ignored");
            require(!changed && pulls.size() == 1 && pulls[0].title == "old", "partial list published");
            require(gh.listPulls("o/r", pulls, changed, err), err);
            require(changed && pulls.size() == 2, "304 after failure lost pagination");
        }
        else if (mode == "search-limit")
        {
            std::vector<Issue> issues;
            require(!gh.searchIssues("many", issues, changed, err), "1000-result limit silently ignored");
            require(!changed && err.find("incomplete") != std::string::npos, "missing truncation error");
        }
        else if (mode == "rate" || mode == "primary" || mode == "forbidden")
        {
            std::string login;
            bool first = gh.currentUser(login, err);
            require(first == (mode == "primary"), "unexpected first response");
            bool second = gh.currentUser(login, err);
            require(second == (mode == "forbidden"), "rate limit/permission handling");
            if (!second) require(err.find("rate limit") != std::string::npos, err);
        }
        else if (mode == "cancel")
        {
            bool ok = true;
            std::thread worker([&] { std::string login; ok = gh.currentUser(login, err); });
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            gh.shutdown();
            worker.join();
            require(!ok, "active request was not cancelled");
            std::string login;
            require(!gh.currentUser(login, err), "request accepted after shutdown");
        }
        else if (mode == "cache")
        {
            std::vector<DeploymentStatus> statuses;
            for (int i = 1; i <= 514; ++i)
                require(gh.deploymentStatuses("o/r", i, 1, statuses, err), err);
            require(gh.deploymentStatuses("o/r", 514, 1, statuses, err), err);
            require(gh.deploymentStatuses("o/r", 1, 1, statuses, err), err);
            gh.invalidate("o/r");
            require(gh.deploymentStatuses("o/r", 514, 1, statuses, err), err);
        }
        else if (mode == "poller")
        {
            PollerConfig cfg;
            cfg.interval = 3600;
            cfg.threads = 1;
            Poller poller(gh, cfg, [] {});
            poller.start();
            auto wait = [&] {
                for (int i = 0; i < 500; ++i)
                {
                    auto state = poller.snapshot();
                    if (!state.busy && state.lastSync != 0) return state;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                throw std::runtime_error("poller timed out");
            };
            auto first = wait();
            require(first.error.find("(+1)") != std::string::npos, "independent errors not retained");
            require(first.deployments.size() == 1 && first.deployments[0].last.state == "success", "initial deployment status");
            auto next = [&] {
                auto version = poller.version();
                poller.refreshRepo("o/r");
                for (int i = 0; i < 500; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    auto state = poller.snapshot();
                    if (poller.version() > version && !state.busy) return state;
                }
                throw std::runtime_error("refresh timed out");
            };
            auto second = next();
            require(second.error.find("deployment statuses") != std::string::npos, "status failure not surfaced");
            require(second.deployments[0].last.state == "success", "status failure discarded last known state");
            auto third = next();
            require(third.error.empty(), "recovered errors not cleared");
            require(third.deployments[0].last.state == "failure", "recovered deployment status not applied");
            gh.shutdown();
            poller.stop();
        }
        else throw std::runtime_error("unknown mode");
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
    curl_global_cleanup();
}
