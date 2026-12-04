#define Uses_TObject
#include "deployments_window.h"
#include "github.h"
#include "issues_window.h"
#include "log_window.h"
#include "poller.h"
#include "pull_window.h"
#include "pulls_window.h"
#include "run_window.h"
#include "runs_window.h"
#include "ui.h"
#include "util.h"
#include "background_tasks.h"

#include <curl/curl.h>

#include <cstdlib>
#include <unistd.h>
#include <deque>
#include <mutex>
#include <thread>

namespace
{

const char *actionName(RunAction a)
{
    switch (a)
    {
    case RunAction::Rerun:
        return L("Rerun", "Перезапустить");
    case RunAction::RerunFailed:
        return L("Rerun failed jobs in", "Перезапустить упавшие job в");
    case RunAction::Cancel:
        return L("Cancel", "Отменить");
    case RunAction::Delete:
        return L("Delete", "Удалить");
    case RunAction::DeleteLogs:
        return L("Delete logs of", "Удалить логи");
    }
    return "";
}

bool eligible(RunAction a, const Run &r)
{
    bool done = r.status == "completed";
    switch (a)
    {
    case RunAction::Rerun:
    case RunAction::Delete:
    case RunAction::DeleteLogs:
        return done;
    case RunAction::RerunFailed:
        return done && (isFailure(r.conclusion) || r.conclusion == "cancelled");
    case RunAction::Cancel:
        return !done;
    }
    return false;
}

// 1 запуск, 2 запуска, 5 запусков
std::string runsWord(size_t n)
{
    if (gLang == Lang::En)
        return std::to_string(n) + (n == 1 ? " run" : " runs");
    size_t n100 = n % 100, n10 = n % 10;
    const char *w = (n100 >= 11 && n100 <= 14) ? "запусков" : n10 == 1 ? "запуск" : (n10 >= 2 && n10 <= 4) ? "запуска" : "запусков";
    return std::to_string(n) + " " + w;
}

} // namespace

class GhApp : public TApplication, public App
{
public:
    GhApp(GitHub &gh, Poller &poller, std::string startupError);

    static TMenuBar *initMenuBar(TRect r);
    static TStatusLine *initStatusLine(TRect r);

    void idle() override;
    void handleEvent(TEvent &ev) override;
    void getEvent(TEvent &ev) override;

    GitHub &gh() override { return gh_; }
    Poller &poller() override { return poller_; }
    void post(std::function<void()> fn) override;
    void async(std::function<void()> fn) override;
    void finishTasks() { tasks_.finish(); }
    void openRun(const Run &run) override;
    void openFirstLog(const Run &run) override;
    void openLog(const std::string &repo, int64_t jobId, const std::string &title, const std::string &jump) override;
    void runAction(RunAction a, std::vector<Run> runs, std::function<void(bool)> onDone) override;
    void openPull(const PullRequest &pr) override;
    void openDeployment(const Deployment &d) override;
    void openUrl(const std::string &url) override;
    void setLanguage(Lang lang);
    void openDiscussion(const std::string &repo, int number, const std::string &title) override;

private:
    GitHub &gh_;
    Poller &poller_;
    RunsWindow *runs_;
    PullsWindow *pulls_;
    IssuesWindow *issues_;
    DeploymentsWindow *deployments_;
    BackgroundTasks tasks_;
    std::mutex qm_;
    std::deque<std::function<void()>> queue_;
    uint64_t seenVersion_ = 0;
    std::string sentUrl_;
    // Адрес объекта в активном окне (то, что открывает клавиша o)
    std::string currentObjectUrl() const;
    void publishUrl();
    time_t lastTick_ = 0;
};

GhApp::GhApp(GitHub &gh, Poller &poller, std::string startupError) :
    TProgInit(&GhApp::initStatusLine, &GhApp::initMenuBar, &TApplication::initDeskTop),
    gh_(gh),
    poller_(poller)
{
    // Окна обращаются к gApp уже при вставке (отрисовка)
    gApp = this;
    deployments_ = new DeploymentsWindow(deskTop->getExtent());
    deskTop->insert(deployments_);
    issues_ = new IssuesWindow(deskTop->getExtent());
    deskTop->insert(issues_);
    pulls_ = new PullsWindow(deskTop->getExtent());
    deskTop->insert(pulls_);
    runs_ = new RunsWindow(deskTop->getExtent());
    deskTop->insert(runs_);
    if (!startupError.empty())
        post([startupError] { msgBox(startupError, mfError | mfOKButton); });
}

TMenuBar *GhApp::initMenuBar(TRect r)
{
    r.b.y = r.a.y + 1;
    return new TMenuBar(r,
        *new TSubMenu(L("~F~ile", "~Ф~айл"), kbAltF) +
            *new TMenuItem(L("~R~efresh all", "~О~бновить всё"), cmRefresh, kbCtrlR, hcNoContext, "Ctrl-R") +
            *new TMenuItem(L("~L~anguage: Русский", "~Я~зык: English"), cmToggleLang, kbCtrlL, hcNoContext, "Ctrl-L") +
            newLine() +
            *new TMenuItem(L("E~x~it", "~В~ыход"), cmQuit, kbAltX, hcNoContext, "Alt-X") +
        *new TSubMenu(L("~V~iew", "~В~ид"), kbAltV) +
            *new TMenuItem(L("~A~ll", "~В~се"), cmFilterAll, kbNoKey, hcNoContext, "1") +
            *new TMenuItem(L("A~c~tive", "~А~ктивные"), cmFilterActive, kbNoKey, hcNoContext, "2") +
            *new TMenuItem(L("~F~ailed", "~У~павшие"), cmFilterFailed, kbNoKey, hcNoContext, "3") +
            *new TMenuItem(L("S~u~ccessful", "У~с~пешные"), cmFilterSuccess, kbNoKey, hcNoContext, "4") +
            *new TMenuItem(L("~O~ther", "~П~рочие"), cmFilterOther, kbNoKey, hcNoContext, "5") +
            newLine() +
            *new TMenuItem(L("Searc~h~…", "П~о~иск…"), cmSearch, kbCtrlF, hcNoContext, "/") +
            *new TMenuItem(L("~L~atest only", "~Т~олько последние"), cmLatestOnly, kbNoKey, hcNoContext, "L") +
            *new TMenuItem(L("Sor~t~", "Со~р~тировка"), cmSortToggle, kbNoKey, hcNoContext, "S") +
            newLine() +
            *new TMenuItem(L("~R~uns", "~З~апуски"), cmShowRuns, kbNoKey, hcNoContext, "Alt-1") +
            *new TMenuItem(L("~P~ull requests", "Pull ~r~equest'ы"), cmShowPulls, kbNoKey, hcNoContext, "Alt-2") +
            *new TMenuItem("~I~ssues", cmShowIssues, kbNoKey, hcNoContext, "Alt-3") +
            *new TMenuItem(L("~D~eployments", "Р~а~звёртывания"), cmShowDeployments, kbNoKey, hcNoContext, "Alt-4") +
            *new TMenuItem(L("~N~ext window", "Следующее о~к~но"), cmNextMain, kbF2, hcNoContext, "F2") +
            *new TMenuItem(L("Hide PR ~d~rafts", "Скрыть ~ч~ерновики PR"), cmHideDrafts, kbNoKey, hcNoContext, "D") +
        *new TSubMenu(L("~R~un", "~З~апуск"), kbAltR) +
            *new TMenuItem(L("~O~pen", "~О~ткрыть"), cmOpenRun, kbNoKey, hcNoContext, "Enter") +
            *new TMenuItem(L("Open in ~b~rowser", "Открыть в ~б~раузере"), cmOpenBrowser, kbNoKey, hcNoContext, "Ctrl-Enter") +
            *new TMenuItem(L("~L~og", "~Л~ог"), cmShowLog, kbF3, hcNoContext, "F3") +
            newLine() +
            *new TMenuItem(L("~R~erun", "~П~ерезапустить"), cmRerun, kbF5, hcNoContext, "F5") +
            *new TMenuItem(L("Rerun ~f~ailed", "Перезапустить ~у~павшие"), cmRerunFailed, kbF6, hcNoContext, "F6") +
            *new TMenuItem(L("~C~ancel", "О~т~менить"), cmCancelRun, kbF7, hcNoContext, "F7") +
            *new TMenuItem(L("~D~elete", "~У~далить"), cmDeleteRun, kbF8, hcNoContext, "F8") +
            *new TMenuItem(L("Delete lo~g~s", "Удалить ~л~оги"), cmDeleteLogs, kbShiftF8, hcNoContext, "Shift-F8") +
            newLine() +
            *new TMenuItem(L("~M~ark all", "Отметить ~в~се"), cmMarkAll, kbNoKey, hcNoContext, "+") +
            *new TMenuItem(L("~U~nmark all", "~С~нять отметки"), cmUnmarkAll, kbNoKey, hcNoContext, "-") +
        *new TSubMenu("~?~", kbAltH) +
            *new TMenuItem(L("~K~eys", "~К~лавиши"), cmKeysHelp, kbF1, hcNoContext, "F1") +
            *new TMenuItem(L("~A~bout", "~О~ программе"), cmAbout, kbNoKey));
}

TStatusLine *GhApp::initStatusLine(TRect r)
{
    r.a.y = r.b.y - 1;
    return new TStatusLine(r,
        *new TStatusDef(0, 0xFFFF) +
            *new TStatusItem(L("~F1~ Help", "~F1~ Справка"), kbF1, cmKeysHelp) +
            *new TStatusItem(L("~F2~ Windows", "~F2~ Окна"), kbF2, cmNextMain) +
            *new TStatusItem(L("~F3~ Log", "~F3~ Лог"), kbF3, cmShowLog) +
            *new TStatusItem(L("~F5~ Rerun", "~F5~ Перезапуск"), kbF5, cmRerun) +
            *new TStatusItem(L("~F6~ Failed", "~F6~ Упавшие"), kbF6, cmRerunFailed) +
            *new TStatusItem(L("~F7~ Cancel", "~F7~ Отмена"), kbF7, cmCancelRun) +
            *new TStatusItem(L("~F8~ Delete", "~F8~ Удалить"), kbF8, cmDeleteRun) +
            *new TStatusItem(L("~F10~ Menu", "~F10~ Меню"), kbF10, cmMenu) +
            *new TStatusItem(L("~Ctrl-Enter~ Browser", "~Ctrl-Enter~ Браузер"), kbCtrlEnter, cmOpenBrowser) +
            *new TStatusItem(L("~Alt-X~ Exit", "~Alt-X~ Выход"), kbAltX, cmQuit) +
            *new TStatusItem(0, kbShiftF8, cmDeleteLogs) +
            *new TStatusItem(0, kbF9, cmMenu) +
            *new TStatusItem(0, kbCtrlL, cmToggleLang) +
            *new TStatusItem(0, kbCtrlR, cmRefresh) +
            *new TStatusItem(0, kbCtrlF, cmSearch));
}

void GhApp::post(std::function<void()> fn)
{
    {
        std::lock_guard<std::mutex> lock(qm_);
        queue_.push_back(std::move(fn));
    }
    TEventQueue::wakeUp();
}

void GhApp::async(std::function<void()> fn)
{
    auto reportError = [this](const std::string &details) {
        post([details] {
            msgBox(std::string(L("Background operation failed: ", "Ошибка фоновой операции: ")) +
                       details, mfError | mfOKButton);
        });
    };
    auto task = [fn = std::move(fn), reportError] {
        try { fn(); }
        catch (const std::exception &e) { reportError(e.what()); }
        catch (...) { reportError(L("Unknown error", "Неизвестная ошибка")); }
    };
    try { tasks_.start(std::move(task)); }
    catch (const std::exception &e) { reportError(e.what()); }
}

void GhApp::idle()
{
    TApplication::idle();

    std::deque<std::function<void()>> q;
    {
        std::lock_guard<std::mutex> lock(qm_);
        q.swap(queue_);
    }
    for (auto &f : q)
        f();

    uint64_t v = poller_.version();
    if (v != seenVersion_)
    {
        seenVersion_ = v;
        auto st = poller_.snapshot();
        deployments_->updateData(st);
        issues_->updateData(st);
        pulls_->updateData(st);
        runs_->updateData(std::move(st));
    }

    // Раз в секунду перерисовать относительное время и индикаторы
    time_t now = time(nullptr);
    if (now != lastTick_)
    {
        lastTick_ = now;
        message(deskTop, evBroadcast, cmTick, nullptr);
    }
}

void GhApp::handleEvent(TEvent &ev)
{
    TApplication::handleEvent(ev);
    if (ev.what != evCommand)
        return;
    switch (ev.message.command)
    {
    case cmKeysHelp:
        showHelp();
        break;
    case cmNextMain:
        // Переключение по кругу между основными окнами; прочие окна остаются на месте
        if (deskTop->current == runs_)
            pulls_->select();
        else if (deskTop->current == pulls_)
            issues_->select();
        else if (deskTop->current == issues_)
            deployments_->select();
        else
            runs_->select();
        break;
    case cmShowRuns:
        runs_->select();
        break;
    case cmShowPulls:
        pulls_->select();
        break;
    case cmShowIssues:
        issues_->select();
        break;
    case cmShowDeployments:
        deployments_->select();
        break;
    case cmRefresh:
        poller_.refreshAll();
        break;
    case cmToggleLang:
        setLanguage(gLang == Lang::En ? Lang::Ru : Lang::En);
        break;
    case cmAbout:
        msgBox(std::string("ghatv " GHATV_VERSION) +
                   L(" — GitHub Actions dashboard\non Turbo Vision (magiblot/tvision)\n\n",
                     " — панель GitHub Actions\nна Turbo Vision (magiblot/tvision)\n\n") +
                   "https://github.com/roosslan/ghatv",
               mfInformation | mfOKButton);
        break;
    default:
        return;
    }
    clearEvent(ev);
}

std::string GhApp::currentObjectUrl() const
{
    TView *v = deskTop->current;
    if (auto *t = dynamic_cast<TableWindow *>(v))
        return t->currentUrl();
    if (auto *r = dynamic_cast<RunWindow *>(v))
        return r->run().url;
    if (auto *l = dynamic_cast<LogWindow *>(v))
        return l->url();
    if (auto *d = dynamic_cast<DiscussionWindow *>(v))
        return d->url();
    if (auto *d = dynamic_cast<DeploymentWindow *>(v))
        return d->url();
    return "";
}

void GhApp::publishUrl()
{
    // Странице ttyd сообщается адрес текущего объекта невидимой последовательностью OSC 7766:
    // по Ctrl+Enter скрипт страницы сразу открывает его в новой вкладке (см. assets/ctrl-enter.html).
    // Терминалы, которые её не знают, просто игнорируют.
    std::string url = currentObjectUrl();
    if (url == sentUrl_)
        return;
    sentUrl_ = url;
    // Пустая строка в OSC до обработчика страницы не доходит, поэтому «адреса нет» передаётся как «-»
    std::string seq = "\x1b]7766;" + (url.empty() ? std::string("-") : url) + "\x07";
    ssize_t n = ::write(STDOUT_FILENO, seq.data(), seq.size());
    (void) n;
}

void GhApp::getEvent(TEvent &ev)
{
    // Предыдущее событие обработано: сообщить странице адрес текущего объекта до ожидания следующего
    publishUrl();
    TApplication::getEvent(ev);
    // Backspace работает как Esc («назад»), кроме диалогов, где он стирает текст.
    // Диалог может быть и в приложении (inputBox), и на рабочем столе: проверить цепочку текущих
    auto inDialog = [this] {
        for (TView *v = current; v;)
        {
            if (dynamic_cast<TDialog *>(v))
                return true;
            auto *g = dynamic_cast<TGroup *>(v);
            v = g ? g->current : nullptr;
        }
        return false;
    };
    // Ctrl+Enter — открыть в браузере (в ttyd код клавиши передаёт скрипт страницы, см. Dockerfile)
    if (ev.what == evKeyDown && ev.keyDown.keyCode == kbCtrlEnter && !inDialog())
    {
        ev.what = evCommand;
        ev.message.command = cmOpenBrowser;
        ev.message.infoPtr = nullptr;
        return;
    }
    if (ev.what == evKeyDown && ev.keyDown.keyCode == kbBack && !inDialog())
    {
        ev.keyDown.keyCode = kbEsc;
        ev.keyDown.textLength = 0;
    }
}

void GhApp::setLanguage(Lang lang)
{
    gLang = lang;
    // Меню и строка состояния создаются заново с подписями на новом языке
    TRect r = getExtent();
    if (menuBar)
    {
        remove(menuBar);
        TObject::destroy(menuBar);
    }
    menuBar = initMenuBar(r);
    insert(menuBar);
    if (statusLine)
    {
        remove(statusLine);
        TObject::destroy(statusLine);
    }
    statusLine = initStatusLine(r);
    insert(statusLine);
    message(deskTop, evBroadcast, cmLangChanged, nullptr);
    redraw();
}

void GhApp::openUrl(const std::string &url)
{
    if (url.empty())
        return;
    // Браузер открывает вкладку только по действию пользователя, а при перехвате мыши
    // программой ссылки в ttyd не срабатывают. Поэтому интерфейс временно отдаёт терминал:
    // ссылка выводится обычным текстом, и ttyd делает её кликабельной.
    suspend();
    std::string text = std::string("\x1b[2J\x1b[H\n  ") +
                       L("Click the link to open it in a new browser tab:",
                         "Щелчок по ссылке откроет её в новой вкладке браузера:") +
                       "\n\n    " + url + "\n\n  " +
                       L("Press Enter to return.", "Enter — вернуться.") + "\n";
    fputs(text.c_str(), stdout);
    fflush(stdout);
    int c;
    while ((c = getchar()) != EOF && c != '\n' && c != '\r')
        ;
    resume();
    redraw();
}

void GhApp::openDeployment(const Deployment &d)
{
    deskTop->insert(new DeploymentWindow(deskTop->getExtent(), d));
}

void GhApp::openPull(const PullRequest &pr)
{
    deskTop->insert(new PullWindow(deskTop->getExtent(), pr));
}

void GhApp::openDiscussion(const std::string &repo, int number, const std::string &title)
{
    deskTop->insert(new DiscussionWindow(deskTop->getExtent(), repo, number, title));
}

void GhApp::openRun(const Run &run)
{
    deskTop->insert(new RunWindow(deskTop->getExtent(), run));
}

void GhApp::openLog(const std::string &repo, int64_t jobId, const std::string &title, const std::string &jump)
{
    deskTop->insert(new LogWindow(deskTop->getExtent(), repo, jobId, title, jump));
}

void GhApp::openFirstLog(const Run &run)
{
    async([this, run] {
        std::vector<Job> jobs;
        std::string err;
        bool ok = gh_.listJobs(run.repo, run.id, jobs, err);
        post([this, run, ok, jobs, err] {
            if (!ok)
            {
                msgBox(L("Failed to get jobs: ", "Не удалось получить список job: ") + err, mfError | mfOKButton);
                return;
            }
            if (jobs.empty())
            {
                msgBox(L("The run has no jobs", "В запуске нет job"), mfInformation | mfOKButton);
                return;
            }
            const Job *job = &jobs.front();
            for (auto &j : jobs)
                if (isFailure(j.conclusion))
                {
                    job = &j;
                    break;
                }
            std::string title = run.repo.substr(run.repo.find('/') + 1) + " · " + job->name;
            openLog(run.repo, job->id, title, isFailure(job->conclusion) ? "#error" : "");
        });
    });
}

void GhApp::runAction(RunAction a, std::vector<Run> runs, std::function<void(bool)> onDone)
{
    std::vector<Run> ok;
    for (auto &r : runs)
        if (eligible(a, r))
            ok.push_back(r);
    if (ok.empty())
    {
        msgBox(L("The action does not apply to the selected runs", "Действие не применимо к выбранным запускам"), mfInformation | mfOKButton);
        return;
    }
    size_t skipped = runs.size() - ok.size();

    bool confirm = a == RunAction::Delete || a == RunAction::DeleteLogs || a == RunAction::Cancel || ok.size() > 1;
    if (confirm)
    {
        std::string text = std::string(actionName(a)) + " ";
        if (ok.size() == 1)
            text += L("run\n", "запуск\n") + ok[0].workflow + " #" + std::to_string(ok[0].runNumber) + "\n(" + ok[0].repo + ")?";
        else
            text += runsWord(ok.size()) + "?";
        if (skipped)
            text += L("\nSkipped as not applicable: ", "\nНеподходящих пропущено: ") + std::to_string(skipped);
        if (msgBox(text, mfConfirmation | mfYesButton | mfNoButton) != cmYes)
            return;
    }

    async([this, a, ok, onDone] {
        std::vector<int64_t> done;
        std::vector<std::string> errors;
        for (auto &r : ok)
        {
            std::string err;
            bool res = false;
            switch (a)
            {
            case RunAction::Rerun:
                res = gh_.rerun(r.repo, r.id, err);
                break;
            case RunAction::RerunFailed:
                res = gh_.rerunFailed(r.repo, r.id, err);
                break;
            case RunAction::Cancel:
                res = gh_.cancelRun(r.repo, r.id, err);
                break;
            case RunAction::Delete:
                res = gh_.deleteRun(r.repo, r.id, err);
                break;
            case RunAction::DeleteLogs:
                res = gh_.deleteLogs(r.repo, r.id, err);
                break;
            }
            if (res)
                done.push_back(r.id);
            else
                errors.push_back(r.repo + " #" + std::to_string(r.runNumber) + ": " + err);
        }
        post([this, a, ok, done, errors, onDone] {
            if (a == RunAction::Delete && !done.empty())
                poller_.removeRuns(done);
            for (auto &r : ok)
                poller_.refreshRepo(r.repo);
            if (!errors.empty())
            {
                std::string text = L("Errors: ", "Ошибок: ") + std::to_string(errors.size());
                for (size_t i = 0; i < errors.size() && i < 4; ++i)
                    text += "\n" + errors[i];
                msgBox(text, mfError | mfOKButton);
            }
            if (onDone)
                onDone(errors.empty());
        });
    });
}

namespace
{

void applyLang(std::string v)
{
    v = util::lower(v);
    if (v == "ru" || v.rfind("ru_", 0) == 0 || v.rfind("ru-", 0) == 0)
        gLang = Lang::Ru;
    else if (v == "en" || v.rfind("en_", 0) == 0 || v.rfind("en-", 0) == 0)
        gLang = Lang::En;
}

} // namespace

int main(int argc, char **argv)
{
    applyLang(util::env("GHATV_LANG", "en"));
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a.rfind("--lang=", 0) == 0)
            applyLang(a.substr(7));
        else if (a == "--lang" && i + 1 < argc)
            applyLang(argv[++i]);
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::string token = util::env("GH_TOKEN", util::env("GITHUB_TOKEN"));
    std::string startupError;
    if (token.empty())
        startupError = L("No token.\nThe GH_TOKEN environment variable must be set.",
                         "Не задан токен.\nНеобходимо передать переменную окружения GH_TOKEN.");

    PollerConfig cfg;
    cfg.affiliation = util::env("GHATV_AFFILIATION", "owner");
    cfg.runsPerRepo = std::max(1, std::min(100, util::envInt("GHATV_RUNS_PER_REPO", 20)));
    cfg.interval = std::max(10, util::envInt("GHATV_INTERVAL", 60));
    cfg.activeInterval = std::max(3, util::envInt("GHATV_ACTIVE_INTERVAL", 10));
    cfg.threads = std::max(1, std::min(16, util::envInt("GHATV_THREADS", 6)));
    cfg.includeForks = util::envBool("GHATV_INCLUDE_FORKS", false);
    cfg.includeArchived = util::envBool("GHATV_INCLUDE_ARCHIVED", false);
    cfg.owners = util::splitList(util::env("GHATV_OWNERS"));
    cfg.include = util::splitList(util::env("GHATV_REPOS"));
    cfg.exclude = util::splitList(util::env("GHATV_EXCLUDE"));
    cfg.pulls = util::envBool("GHATV_PULLS", true);
    cfg.issues = util::envBool("GHATV_ISSUES", true);
    cfg.deployments = util::envBool("GHATV_DEPLOYMENTS", true);

    GitHub gh(token, util::env("GITHUB_API_URL", "https://api.github.com"));
    Poller poller(gh, cfg, [] { TEventQueue::wakeUp(); });

    auto *app = new GhApp(gh, poller, startupError);
    gApp = app;
    if (!token.empty())
        poller.start();
    app->run();
    // Сначала прервать сеть и дождаться всех пользователей приложения.
    gh.shutdown();
    poller.stop();
    app->finishTasks();
    TObject::destroy(app);
    gApp = nullptr;
    curl_global_cleanup();
    return 0;
}
