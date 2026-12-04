#include "check.h"
#include "background_tasks.h"
#include "i18n.h"
#include <condition_variable>
#include <mutex>

TEST("BackgroundTasks: shutdown joins active workers before destroying their owner")
{
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false, release = false;
    std::atomic<bool> finished{false};
    BackgroundTasks tasks;
    tasks.start([&] {
        std::unique_lock<std::mutex> lock(mutex);
        started = true;
        cv.notify_all();
        cv.wait(lock, [&] { return release; });
        finished = true;
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return started; });
        CHECK(!finished);
        release = true;
    }
    cv.notify_all();
    tasks.finish();
    CHECK(finished);
    // Reap previously completed tasks while continuing to accept work.
    std::atomic<int> count{0};
    for (int i = 0; i < 100; ++i)
        tasks.start([&] { ++count; });
    tasks.finish();
    CHECK_EQ(count.load(), 100);
}

TEST("language: concurrent switching and translation")
{
    BackgroundTasks tasks;
    std::atomic<bool> valid{true};
    tasks.start([&] {
        for (int i = 0; i < 10000; ++i)
        {
            std::string text = L("English", "Russian");
            if (text != "English" && text != "Russian") valid = false;
        }
    });
    for (int i = 0; i < 10000; ++i)
        gLang = i % 2 ? Lang::En : Lang::Ru;
    tasks.finish();
    CHECK(valid);
    gLang = Lang::En;
}
