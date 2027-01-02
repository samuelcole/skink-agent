#pragma once
#include "agent/line.h"
#include "learning/site_guides.h"
#include "learning/site_steps.h"
#include "memory/service.h"
#include <functional>
#include "memory/site_privacy.h"
#include "platform/platform.h"
#include "providers/provider.h"
#include "storage/drafts.h"
#include "storage/items.h"
#include "storage/permissions.h"
#include "storage/preferences.h"
#include "storage/store.h"
#include "storage/suggestions.h"
#include "storage/tasks.h"
#include "tools/page_actions.h"
#include "tools/tool_context.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// Site guides are on trial. Off, nothing is learned, shown or changed, though a
// site can still be forgotten.
bool siteGuidesOn();
// Also on trial, by itself: thinking of a site the person told Skink about when
// a question names none. A site they name can be searched without it.
bool siteSuggestionsOn();
bool siteAuthoringOn();
bool siteLearningOn();
inline constexpr std::size_t kLongestToolName = 64; // online models take no longer one
inline constexpr const char *kGuideRead = "pages__webpane_guide_read";
nlohmann::json guideTool();
// What the window needs to run a listed tool that Skink wrote, or null for any
// other tool. Only the agent sets it, never a site.
nlohmann::json savedTool(const nlohmann::json &listed);
// Whether the window holds this one to reading, so it needs no question.
bool onlyReads(const nlohmann::json &saved);

class Session {
  using json = nlohmann::json;

public:
  void start(const std::string &source, const std::string &root, bool gecko);

private:
  // These fixed replies can be recorded as text without an AI answer.
  static constexpr auto kNothingLeft = "There's nothing left to do.";
  static constexpr auto kActionFailed = "That didn't work. Try asking again.";
  static constexpr auto kControlFailed = "That control didn't work.";
  static constexpr auto kActionNotDone =
      "That isn't done. Skink didn't press or type anything on this page.";
  static constexpr auto kCheckPageBeforeRetry =
      "That didn't work. Check the page before trying again.";
  static constexpr auto kAnswerTooLong =
      "The AI ran out of room before it could answer. Try asking for something shorter.";

  // Guards each turn's pendingPermission: the one awaiting an answer, if any,
  // published outside the approval mutex (which approve() releases for up to 90 seconds
  // while changed.wait_for actually waits, so a concurrent mid-turn
  // session/load never has to wait on a pending permission either).
  std::mutex pendingPermissionGuard;
  struct PendingPermission {
    std::string requestId, toolCallId, title;
    json message;
    // sent only once the request line has actually been written (never
    // re-sent before that); resolved once an answer, a timeout or stop()
    // has decided its outcome (never re-sent after that either, even if
    // the worker hasn't yet woken from its wait to notice).
    bool sent = false;
    bool resolved = false;
    // Set the same instant as sent, to the same wall-clock limit
    // approve()'s own wait_for gives up at. A peek (or session/list)
    // checks this directly, instead of relying on resolved alone: the
    // gap between that wait_for returning on a timeout and approve()
    // actually setting resolved is real wall-clock time with
    // pendingPermissionGuard free in between (nothing holds it across the
    // wait), so sent-and-not-yet-resolved alone can't tell an expired
    // request from one still genuinely pending. Past this deadline, no
    // observer may treat the request as pending, whatever resolved says.
    std::chrono::steady_clock::time_point deadline;
    // True only while a request both has been sent and hasn't already
    // been decided one way or another, including by its own deadline:
    // the one check every outside observer of a pending permission
    // (peekTask, session/list's "waiting") must share. resolved itself
    // is set by whichever of three outcomes decides it first,
    // synchronously, the instant it does: an answer (server.cpp's
    // request_permission reply handler), a cancel (stop()), or - only
    // when neither of those got there first - approve()'s own timeout,
    // set right after its wait_for gives up.
    bool stillPending() const {
      return sent && !resolved && std::chrono::steady_clock::now() < deadline;
    }
  };
  struct Preview {
    std::string token, session;
    json catalog;
    std::vector<common_chat_msg> messages;
    std::string address; // the open page's, as listed with the catalog
    std::future<common_chat_msg> generation;
  };
  struct LiveChat;
  struct Attempt;
  // What one chat's turn knows and is waiting for. Each chat has its own, kept
  // after the turn ends, until the chat is closed or deleted: a preview of the
  // next one reads its tools. Whatever works on a turn is handed it, and never
  // asks which chat is current.
  struct Turn {
    std::string sid;
    // Its chat, set as each turn starts, so that the thread that runs it never
    // looks in live: chats can be opened and closed meanwhile.
    LiveChat *chat = nullptr;
    // Ends this turn, or the preview it may use, and nothing else.
    std::atomic_bool stopped{false};
    // True from just before the turn's thread starts until closeTurn clears
    // it, under taskStream, before the last status is sent. Other work can
    // keep the process busy without any turn running.
    std::atomic_bool running{false};
    // True from the message that starts it until its reply is about to be sent.
    // running clears a little earlier.
    std::atomic_bool active{false};
    // The account it uses, as Provider::who(), and whether the person left that
    // while it ran. Only the dispatch thread uses who. left is under approval.
    std::string who;
    std::optional<std::string> left; // Why this account was left.
    // It goes on with a step that was left, so closing the page stops it.
    // Under taskStream.
    bool resuming = false;
    // The page was closed while this turn waited on a question about something
    // else. That's still theirs to answer, but the turn ends with that call.
    std::atomic_bool endsWithCall{false};
    // The chat's count of closes when this turn's latest call began.
    int closes = 0;
    // Joined before a turn is erased: active clears a moment before it returns.
    std::thread worker;
    // The AI it asks, and its place there, 0 for none: see joinLine(). Null
    // when only one task runs at a time. Only the turn's own thread uses these.
    Line *line = nullptr;
    std::uint64_t place = 0;
    bool first = false; // the person's reply goes ahead of the tasks that wait
    // Waits for a place, or for a server with too much to do.
    std::atomic_bool queued{false};
    // Whether catalog is what a model was given, so a preview may use it.
    bool offered = false;
    std::optional<Preview> plan; // made for this message, and maybe of use
    json catalog;
    // The catalog as the model was last given it. A page's tool that reads
    // differently now is never used as the one the model read about.
    json shown;
    std::string shownHost; // the open page's, as of that list
    // The open page's host for step lines. Unlike openPageHost it isn't
    // cleared to keep the page out of what the model is told.
    std::string listedHost;
    // The host and port exactly as listed: now, and at the model's last request.
    std::string listedAddress, shownAddress;
    std::string initialAddress; // first catalog, before Skink navigates for this question
    bool localTurn = false;
    size_t priorTurns = 0, omittedTurns = 0;
    bool alternate = false; // its AI is alternateLocal
    unsigned long order = 0;  // its message's place in line: see newestMemory
    std::string typedAt;      // when it came, or a retry's first try did
    bool late = false;        // so memory takes it as said back then
    std::string messageId;    // its random ID for the memory service
    bool noted = false; // its log says it's to be remembered, if it ends well
    bool otariWriteFailed = false; // response facts are best-effort, not proof if lost
    // Skink is closing. The person didn't stop it, so what they typed is still
    // saved the next time. Set before stopped.
    std::atomic_bool closing{false};
    // The request this turn waits on, and its answer. Under approval.
    std::string pending;
    std::optional<bool> decision;
    // They typed a message instead of answering. Never a yes, nor a lasting no:
    // the turn ends without a word, and their message is the next one.
    // Cleared by run(). Under approval while a request waits.
    bool replied = false;
    // What the AI's own history says of such a turn. Never shown.
    std::string askedFirst;
    // Under pendingPermissionGuard.
    std::optional<PendingPermission> pendingPermission;
    // With a page open, recallTurn() keeps its reminder of the newest memory
    // here instead of sending it: beside the question, it makes a small model
    // answer from memory and never read the page. run() adds it only if the
    // model answers without a tool and shares a word with the newest memory.
    // Empty when there's none to add.
    std::string heldReminder, newestMemory;
    // Its words are in saying, or were and have been saved. sent: they've gone
    // to the AI. Only its own thread uses these.
    bool saying = false, sent = false;
    bool saysNoMemory = false; // asked to say its memories couldn't be opened
    bool ownSearch = false;
    // The page open beside the chat, from the page server's tools/list reply
    // _meta, read fresh each turn by tools(). Site-controlled text, sanitized
    // before openPageNote() reads it: never treated as instructions. Empty
    // host means no page is open.
    std::string openPageHost, openPagePath, openPageTitle;
    std::string terminalReply;
    bool botCheckHandoff = false; // only the agent's own terminal reply
    // What became of each step of the call under way, for the chat.
    json stepLines = json::array();
    // Steps the AI meant to do that weren't done, because one before them may
    // have changed the page: for the AI, and as the person is told if it stops
    // there. A small one said a message was sent when it had only been typed.
    std::string undoneSteps;
    SkippedSteps undoneShown;
    bool movedOn = false; // an action worked or a lookup found something new
    // In this turn only; never saved to the chat or sent to the model.
    std::set<std::string> lookupAddresses;
    std::set<std::pair<size_t, size_t>> lookupBodies; // size and hash, not page text
    // First message of an online answer streamed alongside page actions.
    std::optional<size_t> answerAt;
    // Password, code and card fields the AI wanted to type in, by name.
    std::vector<std::string> yours;
    // Presses the AI has heard have an empty box beside them. Once is enough:
    // it may be meant to be empty.
    std::set<std::string> emptyTold;
    // They asked for something to be done on the page, and a small model was
    // about to answer without looking at what the page's buttons are.
    bool wantsDone = false;
    // A small model was told it may press a button to find an answer. It can't
    // tell a question from a request well enough, so no press then goes unasked,
    // also on another site or at a higher level. A list of them still shares
    // one question, for they may have asked for all of it. Only in this turn:
    // from the next message the site's own setting decides.
    bool asksEachPress = false;
    // Something was done on the page and it hasn't been looked at since. And
    // the press after which it looked the same as before, until it doesn't.
    bool unseenStep = false, didStep = false, triedStep = false;
    // The window looked for something with a site's own search. Nothing was
    // pressed or typed for it, but it was done.
    bool recalledSite = false;
    bool siteSearched = false;
    std::string changedNothing, laterSiteResult;
    Provider *judge = nullptr; // this turn's AI, for a short question of its own
    std::string lastToolName;
    std::string said; // everything this turn has shown so far
    // What this turn has done on pages, or may have: see alreadyDone().
    std::vector<std::string> done;
    bool hadTool = false; // prior tool step in this attempt, including a lookup
    // This turn's looking up: pages that wouldn't open, whether the last page
    // read still has to be pointed at, and whether a search has run.
    int failedOpens = 0;
    // The person used the page while this turn ran, so the browser refused to
    // open, point at or act on one. leftNote is what they're told at the end.
    bool pageTaken = false, takenThisReply = false;
    void takePage() { pageTaken = takenThisReply = true; }
    std::string leftNote;
    std::string searchText; // what this turn's searches returned
    // The step that was left, while this turn takes it up. Once it's been tried
    // it loses its name: stopped now, it's not one to do again.
    json takingUp;
    bool returning = false; // stays true after dispatch consumes takingUp
    bool stoppedAsking = false; // Stop, at a permission question, isn't a no
    bool unanswered = false;    // nor is a question that ran out
    // When the yes-or-no questions about going on have to be answered by.
    std::chrono::steady_clock::time_point judgeBy;
    // hasRead: since the turn began, or the last yes, after which it may differ.
    bool hasRead = false, searchedWhileTaken = false, leftOnly = false;
    std::vector<std::string> readPages; // what this turn read, oldest first
    bool unpointedRead = false;
    bool sentBackPoint = false;
    bool searched = false;
    bool triedAnother = false; // sent on to another search result, once a turn
    // The last page that loaded this turn, with what was read there.
    struct {
      std::string url, text;
    } loaded;
    // While another search result is tried: the page that was open before it,
    // what was read there, and the answer that came from it. Until the turn
    // ends, only the other page can be read and pointed at.
    struct {
      std::string url, text, answer;
      std::string missed; // the passage that wasn't on the other page
      size_t said = 0;    // how much of the turn was already on screen
      bool tried = false; // the other page was asked for
      bool read = false;  // and read
      bool over = false;  // it didn't open, or wants a person: answer stands
      bool lost = false;  // nothing else loaded, and this one may be gone
      bool shows = false; // the answer given is from this page, not the other
      bool wanted = false; // it's from someone looking for the same thing
    } before;
    // The window stopped saying what it offers, so nothing more is done.
    bool toolsLost = false;
    // Addresses in this turn's message, and which of them were tried.
    std::vector<std::string> typedNow, typedOpened;
    std::set<std::string> placesNow; // named in this message, not prior turns, memories or pages
    std::string asked; // the message being answered, as the person sees it
    // Repeated beside what a search led to. Empty if it's too long for that.
    std::string quotedQuestion;
    // For picking which part of a long page answers the question: this turn's
    // own words, plus the turn before it when this one has few of its own (a
    // follow-up like "does he mean more or fewer?"). Unlike quotedQuestion,
    // never shown to the model and never length-capped.
    std::string excerptQuestion;
    bool siteFailed = false, remoteOnly = false;
    // Another call in the same reply can lose its chance to run. Its
    // adapter still owes the window and the task log a failed step.
    std::optional<std::string> queuedReceipt() const {
      if (replied)
        return "Not done. The user wrote back instead.";
      if (siteFailed || toolsLost)
        return "Not done.";
      if (!terminalReply.empty())
        return terminalReply;
      return std::nullopt;
    }
    std::string quickControl;
    // They pressed Skink's button on a page, with nothing typed. The message is
    // the page's text, and Skink says something about it: no tool is offered,
    // and none runs.
    bool looks = false;
    bool onSelection = false; // and part of the page was selected
    // They said this message aloud to the window, which marks each one. Only
    // these words let a model use the page's own controls.
    bool spoken = false;
    bool retry = false; // window hint, checked against this chat's task log
    bool openedRequest = false;
    bool keptOpen = false; // the person declined a close this turn
    bool keepPage = false; // a retry must not replace even a hidden page
    std::string requestedAddress;
    bool onlyOpening = false; // the turn asked to open an address, and no more
    bool addressOnly = false; // the same, and it stays so once it's opened
    bool askedAI = false;     // an AI was given something of this turn
    std::string unlogged; // its AI, until the log says it is about to get the words
    json aiSnapshot; // browser chrome's facts at send time, kept on the sent row
    // It had to wait for an online AI, so the window is asked again before the
    // words go: see askToSend(). unsent: there was no yes, and they never went.
    bool asksToSend = false, unsent = false;
    // The completed tasks this turn's last search found, as the model was given
    // them, and whether the person's own words ask for one: see archive.cpp.
    json foundTasks = json::array();
    std::optional<bool> archiveWanted;
    // What they said, this turn, to sharing tasks done with another AI.
    std::optional<bool> othersShared;
    bool othersUnanswered = false; // asked, and nobody said yes or no
    std::atomic_bool learnStopped{false}; // optional question and, with several tasks, saved tools
    bool useSteps = false;              // learned guides, and the site's own, may be used
    std::optional<SiteTrace> siteTrace; // absent unless this turn may teach
    struct SiteDraft {
      std::string origin, topic;
      json tool;
    };
    std::vector<SiteDraft> siteDrafts;
    std::vector<std::string> siteSaveNames; // publisher names, including tools not offered
    std::vector<common_chat_msg> writingContext; // exact final generation, never persisted
    std::string textSite;               // the last site whose own llms.txt was looked for
    bool savedToolsRun = false;         // the window can run tools Skink wrote
    // What this turn's AI was told of them: the site, and the words.
    std::vector<std::pair<std::string, std::string>> toolNotes;
    // Bound to the exact saved definitions at the start of this question.
    bool indexedSites = false;
    std::vector<json> siteIndex;
    bool guideReadable = false;         // something was named that loads on its own
    std::string guidedSite; // the last site this turn's model saw a guide for
    std::set<std::string> visitSites; // observed origins shown this turn
    std::string linkOutline; // ref hints only; the window checks the live link
    std::vector<std::string> guideSuffixes; // appended to online open results for this turn only
  };
  std::map<std::string, Turn> turns;
  // Runs what belongs to no turn. Only the thread that reads requests uses it,
  // and each turn's.
  std::thread worker;
  void startWork(std::function<void()> work);
  // Waits for every thread that has ended, and settleAll() for all of them,
  // which were told to.
  void settle();
  void settleAll();

  // The chat last opened or prompted. Only the thread that reads requests uses
  // it: a running turn has its own sid in Turn.
  std::string sid;
  // For work that belongs to no turn: stopped ends it, and busy is true while
  // there is some. No turn starts then, and it starts only when none runs.
  std::atomic_bool stopped{false}, busy{false};
  // The window can show several tasks at work, and said so in initialize. If
  // not, one turn runs at a time.
  std::atomic_bool severalTasks{false};
  // Whether something is being done that this has to wait for: by any chat, or
  // for a window that shows several tasks, by this one.
  bool occupied() const;
  bool occupied(const std::string &key) const;
  // Four tasks can use an online AI at once. The one on this computer, and
  // Codex, take one at a time.
  Line onlineLine{4}, localLine{1}, codexLine{1};
  Line &lineFor(const Provider &provider) {
    return provider.id == "native" ? localLine
           : provider.id == "codex" ? codexLine
                                    : onlineLine;
  }
  // Waits until the turn may ask its AI. It keeps the place until it ends or
  // asks the person something. Throws if it's stopped first.
  void joinLine(Turn &turn);
  void leaveLine(Turn &turn);
  void showQueued(Turn &turn, bool queued);
  std::mutex output, approval;
  // The order of locks, as one rule: take them only downwards, and never wait
  // for one that stands higher than one already held.
  //   1. the item list's file lock (Items::locked)
  //   2. approval
  //   3. taskStream
  //   4. pendingPermissionGuard, otherStoresGuard
  //   5. a ChatStore's own guard
  //   6. memoryAccess, then memoryGuard
  //   7. a Line's own lock, output
  // Items::recoverPending() may be called with 2 to 5 held, because it only
  // tries the list's lock and never waits for it.
  // taskStream is not a leaf itself - it nests
  // pendingPermissionGuard - but nothing taskStream-holding code calls
  // ever takes approval or output, so it can never be the middle of a
  // cycle. The worker holds it across logging a task event and sending
  // its live counterpart, so the two never happen with a reader's
  // flush-snapshot-replay interleaved between them; the reader holds it
  // across that whole flush, snapshot and replay (including a re-sent
  // permission and the final _skink/task) so it can never straddle a
  // live write either way. approve() never holds it while actually
  // waiting for an answer: changed.wait_for releases approval (and this
  // is only ever taken nested inside approval) for up to 90 seconds
  // while it waits.
  std::mutex taskStream;
  std::condition_variable changed;
  // Numbers every request this process sends, so no two chats' can match.
  std::atomic_int serial{0};
  bool localTools = false;
  std::string storeRoot;
  // The AI on this computer, for a client whose own is online. Whoever has a
  // place in localLine loads it.
  std::shared_ptr<Provider> alternateLocal;
  std::once_flag localStarted;
  std::shared_ptr<Provider> routedLocal();
  void loadAlternate(Provider &provider);
  // Set once in start(), never mutated after, so it needs no lock to read.
  bool backgroundLoadActive = false;
  // Pairs with modelStatus: whichever of initialize or the startup load's
  // own completion gets here first finishes reading-or-writing the state
  // and sending its message before the other can start, which is what
  // keeps the two in order on the wire.
  std::mutex modelStatusGuard;
  json modelStatus;
  void onModelLoadDone(const ModelLoadOutcome &outcome);
  bool browserClient = false;
  std::atomic_bool memoryEnabled{false};
  std::atomic_bool clearingVisits{false};
  // The service, once it has started. memoryAccess is held only to copy, set
  // or drop it, never during a call. Taken before memoryGuard, never the
  // reverse.
  std::shared_ptr<MemoryService> memory;
  std::mutex memoryAccess;
  // One thread of its own starts the service, which can take a minute, and
  // does what came meanwhile and what the client asks for. memoryGuard holds
  // these.
  struct MemoryWork {
    std::shared_ptr<Provider> judge; // the AI the message went to, and no other
    std::string text;                // to save
    json provenance;
    json id = nullptr, call = nullptr; // or the client's own request
    PersonalTerms terms = {}; // what the user said, for a site's record
    bool guide = false;
    unsigned long order = 0; // its place in line: see newestMemory
    bool late = false;       // late whatever its place
    bool ahead = false;      // something newer waits for it: see saveAhead
    int failed = 0;          // how often it came to nothing by itself
    int refused = 0;         // how often its AI gave no answer about it
    bool counts = false;     // it gave none since it last did about another
    int passed = 0; // how often it then did about another, but not about this
    bool yields = false;     // put off before: gives way again, see saveAhead
    // It has had its three tries, the last since its AI answered about another.
    // The next such answer gives it up: see retain(). Without counts nothing
    // would, so then it's asked about again.
    bool spent() const { return refused >= 3 && passed && counts; }
    std::string turn; // its random ID for the service, the same at every try
    bool early = false; // typed before the service had seen to all before it
    bool again = false; // left for later before: see newestJudges
    bool leftOver = false; // typed before Skink was last closed
    bool trackOtari = false; // a new Gecko task can record each comparison
    bool otariWriteFailed = false;
  };
  // What was typed before Skink was last closed and isn't known to be saved, by
  // the who() of the AI it was said to. It waits here, in order, until that AI
  // or the one on this Mac is used: see takeUp(). Under memoryGuard.
  std::vector<std::pair<std::string, MemoryWork>> leftOver;
  void findLeftOver();
  void takeUp(const std::shared_ptr<Provider> &judge);
  void dropLeftOver(const std::string &chat);
  void forgetLeftOver(const std::string &who); // or how the who() of several ends
  void memoryIsDone(const MemoryWork &work);
  std::mutex memoryGuard;
  std::condition_variable memoryChanged;
  std::thread memoryWorker;
  std::atomic_bool memoryStopped{false};
  bool memoryStarting = false, memoryBusy = false;
  // Why the last start failed: "start", or "unreadable" if the memories are
  // there and can't be read. Empty once one works, and while there's no
  // service to start, as during its download.
  std::string memoryFailed;
  bool memoryAgain = false; // asked for during a start: if it fails, try again
  json memoryTools;                 // null until it has started
  std::vector<json> memoryWaiting;  // ids of unanswered "connect" requests
  std::deque<MemoryWork> memoryWork;
  // What the person types, and what they change in the list of what Skink
  // remembers, is numbered as it comes. newestMemory is the last of those that
  // did something. The service is told that anything older is late, so that it
  // undoes nothing newer. Both under memoryGuard.
  unsigned long memoryOrder = 0, newestMemory = 0;
  std::chrono::milliseconds lastTime{}; // the last nextTime(), same guard
  std::string nextTime();
  // Whether some of what was typed while the service started isn't saved yet,
  // unless the Mac is too short of memory for that. Call with memoryGuard.
  bool catchingUp() const;
  bool savingEarly = false, savesHeldBack = false;
  bool waitedInVain = false; // for these: no question waits for them again
  void changedMemories(unsigned long order);
  void takePlace(Turn &turn);
  // What no AI has judged yet. The service stores nothing of it, because it
  // could hold a password. If the agent closes, the task's log still has it:
  // see leftOver. Also what may or may not have been saved, as late. In order.
  std::deque<MemoryWork> unjudged;
  std::deque<MemoryWork>::iterator nextUnjudged(const Provider &judge);
  // The online AI the latest message to each account went to, by who(). What is
  // asked again goes to it if only the model changed since: the person may have
  // replaced one that could store what it's sent. Under memoryGuard.
  std::map<std::string, std::shared_ptr<Provider>> newestJudges;
  // What every connection to an account shares, by who(). Only the dispatch
  // thread uses it.
  std::map<std::string, std::shared_ptr<std::atomic_bool>> accounts;
  void joinAccount(Provider &provider);
  void leaveAccount(const std::string &who, const std::string &reason);
  void forgetJudge(const std::string &who);
  void leaveUnjudged(MemoryWork &&work);
  // A message won't be remembered: its AI gave no answer about it three times,
  // or too many wait. Every such loss comes here, with memoryGuard held, and
  // the client is told.
  void giveUp(const MemoryWork &work);
  // Turns that ended while a newer one may still have been saving their words.
  // If those are put off after all, they don't wait for the next message to
  // their AI: nobody may ever say anything more to it.
  std::set<unsigned long> endedMeanwhile;
  // With several tasks: what was typed in turns that are still at work, in
  // order. It's saved when its turn ends, or just before anything typed later
  // is: that may depend on it, and a late one costs its AI more questions.
  // Until its words have gone to the AI, a turn can be stopped without
  // anyone having them, so nothing is saved of it. Under memoryGuard.
  // What goes ahead of something newer has this long in all, so that an AI that
  // gives no answer can't keep a "Forget ..." waiting.
  static constexpr auto aheadTime = std::chrono::seconds(10);
  // How much of that was used up since the last ordinary save, also before the
  // newer message's own memories were looked up. That save starts it afresh.
  std::chrono::steady_clock::duration aheadTook{};
  std::chrono::steady_clock::time_point aheadUntil();
  bool saveAhead(MemoryService &service, MemoryWork &older,
                 const std::atomic_bool &stop, bool inTurn,
                 std::chrono::steady_clock::time_point until,
                 bool holdsUp = false);
  // The order of each typed message that's being saved now: by its own turn, or
  // by the worker (0 if none).
  std::set<unsigned long> savingNow;
  unsigned long workerSaves = 0;
  // The worker waits in localLine, ahead of the tasks there, for saves that a
  // newer turn waits for. A turn that has the place can give it to them.
  bool savesInLine = false;
  void savesOlderFirst(Turn &turn, std::unique_lock<std::mutex> &guard);
  struct Saying {
    MemoryWork save;
    bool sent;
  };
  std::deque<Saying> saying;
  void startSaying(Turn &turn, const std::shared_ptr<Provider> &judge,
                   const std::string &text);
  void askToSend(Turn &turn);
  void sendsWords(Turn &turn);
  void logSent(Turn &turn);
  OtariAttempt watchOtari(Turn &turn);
  void stopSaying(Turn &turn);
  std::optional<std::vector<MemoryWork>>
  typedBefore(Turn &turn, std::unique_lock<std::mutex> &guard);
  MemoryWork saveFor(const Turn &turn, std::shared_ptr<Provider> judge,
                     const std::string &text) const;
  void beginMemory(std::unique_lock<std::mutex> &guard);
  void runMemory();
  bool startMemory();
  bool doMemoryWork();
  void putBack(MemoryWork &&work);
  void refuseMemory(std::unique_lock<std::mutex> &guard);
  void closeMemory();
  std::shared_ptr<MemoryService> currentMemory(); // null once it has ended
  void dropMemory(const std::shared_ptr<MemoryService> &used);
  // One memory for every provider, at STORE/memory.
  // Whether an online model may be given memories and judge what to keep. Only
  // the client can say so, because it's the one that tells the user what goes
  // online. Set once in start().
  bool onlineMemory = false;
  bool remembers(const Provider &provider) const;
  void openMemory(const Provider &provider);
  std::function<void()> memoryRequest(const std::shared_ptr<Provider> &provider,
                                      const json &id, const json &params);
  json memoryCall(MemoryService &service, const MemoryWork &work);
  void answerMemoryCall(MemoryService &service, const MemoryWork &work);
  std::string recallTurn(Turn &turn, Provider &provider,
                         const std::string &text, std::string &note);
  std::string recalled(Turn &turn, MemoryService &service, Provider &provider,
                       const std::string &text);
  std::string siteFile(Turn &turn, const std::string &origin, const std::string &path);
  std::string publisherNotes(Turn &turn, const std::string &site);
  void offerGuide(Turn &turn, const std::string &notes);
  // Adds the tools Skink wrote for the open site to the site's own.
  bool mayUseSavedTools(const Turn &turn, const std::string &origin) const;
  std::string savedToolNotes(Turn &turn, const std::string &site);
  void indexSiteTools(Turn &turn);
  std::string standingTools(const Turn &turn) const;
  static bool expectedToolSite(const Turn &turn, const std::string &origin);
  std::string runIndexedTool(Turn &turn, const json &args);
  std::optional<std::vector<common_chat_msg>> withoutSavedTools(const Turn &turn, const std::vector<common_chat_msg> &messages) const;
  bool savedToolStands(const Turn &turn, const json &saved) const;
  void addSavedTools(Turn &turn, const json &reply, const std::vector<std::string> &sites, json &list);
  std::string readGuide(Turn &turn, const json &args);
  void addSiteSaves(Turn &turn, const std::vector<std::string> &sites, json &list);
  std::string stageSiteSave(Turn &turn, const std::string &name, const std::string &origin, const json &args);
  // What a finished turn teaches. It's all copied out before the task ends, so
  // that learning touches nothing of a chat that may be used again meanwhile.
  struct Lesson {
    SiteTrace trace;
    PersonalTerms terms;
    std::vector<std::string> recalled;
    std::vector<Turn::SiteDraft> drafts;
    std::vector<common_chat_msg> conversation;
    common_chat_tool topic;
    // Set when the AI may also write a tool for the site that was open.
    std::string open;
    size_t longest = 0; // a tool's name
    common_chat_tool save;
    std::vector<std::string> sites; // the names of the site's own tools
  };
  std::optional<Lesson> lesson(Turn &turn);
  void learnSites(Turn &turn, const Lesson &lesson, Provider &provider);
  void stopLearning();
  // A site they told Skink of, and what to look for there: memory/favorites.cpp.
  struct Favorite {
    std::string url, search, context;
  };
  Favorite favorite(Turn &turn, Provider &provider, const std::string &asked);
  void retainTurn(Turn &turn, std::shared_ptr<Provider> provider,
                  const std::string &text);
  bool saveMessage(MemoryService &service, MemoryWork &save,
                   const std::atomic_bool &stop, bool inTurn,
                   const std::atomic_bool *callerStop = nullptr);
  void retain(MemoryService &service, MemoryWork &save,
              const std::atomic_bool &stop, bool inTurn);
  Permissions permissions;
  Preferences preferences;
  SiteGuides siteGuides; // shared by every task; it locks itself
  // What's known about the site that just opened, once for each visit.
  std::string siteNotes(Turn &turn, const std::string &tool,
                        const std::string &text);
  Items items;
  bool removalPending = false;
  void itemRequest(const json &id, const json &p);
  Drafts drafts;
  void draftRequest(const json &id, const json &p);
  Suggestions suggestions;
  void suggestionRequest(const json &id, const json &p);
  void seedFirstDaySuggestions();
  bool chatExists(const std::string &key) const;
  void describeItem(json &item);
  bool endedIn(const json &branch) const;
  void removeItem(const json &id, const std::string &target);
  bool browserApprovals = false;
  // Whether this window offers "Do it for me". Until it says so, a level saved
  // by another one goes no further than asking first.
  std::atomic_bool offersOnOwn = false;
  Permissions::Acting acting(const std::string &origin) const;
  std::string openPageNote(const Turn &turn) const;
  json completedTasks(const Turn &turn) const;
  bool offersArchive(const Turn &turn) const;
  bool wantsArchive(Turn &turn, Provider &provider);
  std::string readArchive(Turn &turn, const std::string &name, const json &args);
  std::string onlineHint(const Turn &turn) const;
  // Whether this turn's model may be given the web search: the local model
  // anywhere, an online one only in the new UI. The old UI, which approves
  // actions itself, has its own search and its own rule for online models.
  bool searches(const Turn &turn) const {
    return turn.localTurn || (browserClient && !browserApprovals);
  }
  // A page's own tools go to an online model only in the new UI, where the
  // agent asks before each use.
  bool siteToolsOnline(const Turn &turn) const {
    return !turn.localTurn && searches(turn);
  }
  // Scrolling, zoom, history and playback. The old window gives them to its
  // local model for any message, and asks for itself.
  bool offersControls(const Turn &turn) const {
    return turn.spoken || (turn.localTurn && (!browserClient || browserApprovals));
  }
  std::string controlRefusal(const Turn &turn) const;
  bool canLookUp(const Turn &turn) const;
  static bool shownBefore(const Turn &turn);
  static bool namesOpenSite(const Turn &turn);
  static bool mayStillUse(const std::string &tool) {
    return tool == "pages__webpane_read" || tool == "pages__webpane_snapshot" ||
           tool == "pages__webpane_point";
  }
  common_chat_msg chooseAnswer(Turn &turn, Provider &provider,
                               const std::string &asked, common_chat_msg got,
                               bool usable);
  void goBack(Turn &turn);
  void pointAtAnswer(Attempt &attempt, Provider &provider,
                     const std::vector<common_chat_msg> &messages);
  void record(Turn &turn, const std::string &visible, const std::string &note);
  // Saves and logs a question that failed before run() could start its turn.
  void recordUnstarted(Turn &turn, const std::string &visible,
                       const std::string &stopReason, bool userTyped);
  void sayQuestion(const std::string &key, const std::string &text, bool typed,
                   bool retry = false);
  static bool replacesFailure(const std::vector<json> &events, size_t end,
                              const std::string &question, size_t prior);
  static std::optional<size_t> retriedTurn(const std::vector<json> &events, size_t i);
  static std::string firstAsked(const std::vector<json> &events);
  std::optional<Preview> preview;
  // The chat last prompted: a preview is only made for that one.
  std::string catalogSession;
  std::string hint(const Turn &turn, const std::string &asked) const;
  std::string instructions(const Turn &turn) const;
  common_chat_msg generate(Turn &turn, Provider &provider,
           const std::vector<common_chat_msg> &messages,
           const std::vector<common_chat_tool> &tools,
           const agent_cpp::ResponseCallback &chunk = {},
           bool speakOnly = false, bool mayAnswer = true);
  void anticipate(Provider &, const json &);
  void discardPreview();
  static bool siteTool(const std::string &name);
  bool offersObservation(const json &definition) const;
  bool sameArguments(const Turn &, const std::string &name, json past, json next) const;
  ChatStore store;
  // The provider this process runs, and the stores of chats that others
  // started, opened when one is first needed. A chat stays in the store of
  // the provider that started it, which its key names.
  std::string homeId;
  std::map<std::string, ChatStore> otherStores;
  std::mutex otherStoresGuard;
  static std::string startedWith(const std::string &key);
  std::string storeDirectory(const std::string &key) const;
  ChatStore &storeFor(const std::string &key);
  // A retry can propose fewer controls than were left. Until a dispatch,
  // refusal or new request, only the original list describes what was left.
  class LeftNotice {
    SkippedSteps original, deferred;

  public:
    void remember(const SkippedSteps &candidate, bool stopped);
    void defer(const SkippedSteps &steps);
    void clear() {
      original.clear();
      deferred.clear();
    }
    bool empty() const { return original.empty(); }
    std::string text() const { return didNotTry(original, deferred); }
  };
  struct LiveChat {
    std::pair<std::string, std::string> endpoint;
    std::vector<common_chat_msg> history;
    bool denied = false;
    bool recalled = false;
    std::vector<std::string> restoreGuard;
    std::string cwd, lastProvider;
    // The agent's own durable record of this task, replayed to any client
    // that loads this session, mid-turn or after a restart. Retry markers
    // select saved pairs to omit; log content is not copied to the model.
    TaskLog task;
    // Physical indices in chats.json, which keeps every attempt for recovery.
    std::set<size_t> superseded;
    // The last question's index there, and its typedAt, for a retry of it.
    std::optional<size_t> askedTurn;
    std::string askedAt;
    // What this chat was given from memory, and answers that may repeat it.
    // None of it may reach a page: see tools/disclosure.h.
    std::vector<std::string> recalledTexts;
    std::map<std::string, std::string> siteFiles; // llms.txt and what it links to, never saved
    // Only live, browser-confirmed messages. Never populated from history.
    std::set<std::u32string> searchWords;
    void noteSearchWords(const std::string &visible);
    bool lookedInCompletedTasks = false;
    // This task's own last question, raw and uncapped, for picking which
    // part of a long page answers a short follow-up ("does he mean more or
    // fewer?"). Per task: a Session serves many at once, and one task's
    // words must never pick another's excerpt.
    std::string priorVisible;
    // No continuation after switching AI, leaving its account or restoring
    // history whose original recipients we can't establish.
    bool mayContinue = true;
    std::string writingModel;
    std::shared_ptr<std::atomic_bool> writingAccount;
    // How far Skink set itself to go in this chat, by the site's origin, for
    // and what the person's settings for that site were then. Once they choose
    // something else, their choice counts and this doesn't: see actingLevel().
    std::map<std::string, std::pair<ActingLevel, Permissions::Acting>> levels;
    // Sites where the person said no to Skink going further in this chat, with
    // their settings then. It doesn't ask again unless they change those.
    std::map<std::string, Permissions::Acting> raisesDenied;
    // What Skink asked about when the person wrote back instead of answering,
    // for their next message only: a small model forgets its own calls.
    std::string proposed;
    // The call that was left because the person was using the page, and what
    // they had asked for. If they hand the page back next, a local model gets
    // both again, since its history keeps no calls. The task log keeps what a
    // restart needs: see TaskLog::handBack.
    json leftUndone;
    // Kept across task switches, never reconstructed from the task log.
    LeftNotice leftNotice;
    std::string leftAsked;
    // The last look at the whole page, without its refs, and what was pressed
    // since. If it looks the same, the press did nothing to see. Its size and
    // hash, so that no page's text is kept.
    std::pair<size_t, size_t> look{};
    std::string pressedSince;
    // For wording the next question only. Never saved or given to a model.
    std::deque<ButtonPress> confirmedPresses;
    // Whether the window was told so. Until then there's nothing to take up.
    bool leftOffered = false;
    // How often the person closed the task's last page. A step that was left
    // carries the count from then, so a close withdraws it without touching
    // what the running turn is working with. Under taskStream.
    int closes = 0;
    bool stands(const json &left) const {
      return left.is_object() && left.at("closes") == closes;
    }
    // The turn that offered it was stopped, failed or reached the limit, so its
    // last words are no answer.
    bool leftCut = false;
    bool leftTyped = false; // leftAsked is the person's own words
    // Addresses the person typed in this task, oldest first, and sites that
    // its searches and pages have mentioned. See asTyped().
    std::vector<std::string> typedAddresses;
    std::set<std::string> seenSites;
    // Every site the person named by address, local ones too. See notePlaces().
    std::set<std::string> typedPlaces;
    void noteTyped(const std::vector<std::string> &addresses);
    bool toldNoMemory = false; // the person read that they couldn't be opened
  };
  // The UI can return to an already mounted editor without another
  // session/load. Only a successful load or new can bind a chat. Only the
  // thread that reads requests uses this map, as with turns. A turn has its
  // own chat in it, which stays where it is.
  std::map<std::string, LiveChat> live;
  // Chats with a close that couldn't be written down. Every offer in such a
  // log is from before it: offerHandBack() writes the close first. They stay
  // withdrawn, also when the chat is opened again, for as long as this process
  // runs. Under taskStream.
  std::set<std::string> unsavedCloses;
  // Chats whose page was last seen asking for proof of a person. A chat can be
  // closed and opened again with the page still there. Used like live.
  // userWordsGuard guards it.
  std::set<std::string> botChecks;
  bool asksForPerson(const std::string &key);
  void noteBotCheck(const std::string &key, bool asks);
  void noteRecalled(LiveChat &chat,
                    const std::vector<std::string> &texts);
  // The user's own words in each chat this process has seen, never saved. They
  // outlive a reload, and a site's map can be saved while a turn is running,
  // so they have their own lock. Nothing else is locked while it's held.
  struct UserWords {
    PersonalTerms terms;
    // Whole messages the user typed, which they may send where they like.
    std::vector<std::string> messages;
  };
  std::mutex userWordsGuard;
  std::map<std::string, UserWords> userWords;
  void noteUserWords(const std::string &key, const std::string &visible,
                     bool typed);
  void noteTypedIntoPage(Turn &turn, const json &args);
  void noteChosen(Turn &turn, const PageStep &step);
  // Why a call must not run whatever anyone approves, or empty.
  std::string refusal(Turn &turn, const std::string &name, const json &args);
  // Strips what's about the user from a site's saved map or tool.
  // stored is the site's current map, or null.
  PersonalTerms personalTerms(const json &meta);
  json siteEpisode(const json &params);
  void observeVisit(Provider &provider, const json &id, const json &params);
  json siteRecord(const std::string &tool, json arguments, json &meta,
                  const json &stored, PersonalTerms terms);

  void sendTask(const std::string &key, const TaskLog &log,
               const std::string &status,
               const std::optional<std::string> &stopReason = std::nullopt,
               const json &waiting = nullptr);
  // Replays one session's task log as standard ACP session/updates, under
  // taskStream (assumed already held by the caller): flush, snapshot and
  // emit as one atomic step relative to any live write.
  std::string_view replayTaskLocked(const std::string &key);
  std::string_view chatProvenance(const std::string &key, const std::string &account);
  static json readAISnapshot(const json &value);
  std::string_view retentionCrossing(const std::string &key, const json &target);
  bool priorOtariNoTraining(const std::string &key);
  static bool fixedAnswer(std::string_view words);
  // The ordinary cold-load case: takes taskStream itself, flushes, and
  // replays.
  std::string_view replayTask(const std::string &key);
  void restoreLeft(const std::string &key);
  // The model's words, asked this alone. Empty with no answer by turn.judgeBy.
  std::string askAlone(Turn &turn, Provider &provider,
                       const std::string &question);
  std::string yesOrNo(Turn &turn, Provider &provider,
                      const std::string &question, bool plain = false);
  std::string meansGoOn(Turn &turn, Provider &provider, const std::string &message,
                 const std::string &asked);
  std::string corrects(Turn &turn, Provider &provider,
                       const std::string &message, const std::string &asked);
  void offerHandBack(Turn &turn, const std::string &note);
  static json unnamed(const json &step);
  void pageClosed(const std::string &key);
  void endResumed(Turn &turn);
  bool asksMore(Turn &turn, Provider &provider, const std::string &message);
  // wanted: the page is an advert from someone looking for the same thing.
  enum class Gives { yes, no, wanted };
  bool onlyLost(Turn &turn, Provider &provider, const std::string &asked,
                const std::string &answer);
  Gives givesIt(Turn &turn, Provider &provider, const std::string &asked,
                const std::string &answer, const std::string &page);
  bool answeredAll(Turn &turn, Provider &provider, const std::string &asked,
                   const std::string &answer);
  bool pageUsed(Turn &turn, bool reporting = false);
  static bool needsPage(const std::string &name) {
    return name == "pages__webpane_open" || name == "pages__webpane_point" ||
           name == "pages__webpane_act" || name == "pages__set_site_level" ||
           name == kControl;
  }
  std::string openSite(const Turn &turn) const;
  // page: which page the offer is about, in the form the window gives its tools.
  static json handBackMeta(const std::string &tool, const std::string &site,
                           const std::string &page);
  // Whether the call does something on the site that's open.
  static bool actsOnSite(const std::string &name) {
    return siteTool(name) || name == "pages__webpane_act";
  }
  // The mid-turn peek case (session/load of the session busy in this very
  // process): takes taskStream itself, flushes, replays, and then - still
  // inside that same critical section - re-sends the exact same pending
  // permission (only if it's been sent and isn't resolved yet) or reports
  // "running", and sends the resulting _skink/task. Nothing here may take
  // the approval mutex.
  void peekTask(const std::string &key);
  // The task's status, and the stopReason of the turn that produced it, for
  // whatever a cold load finds once nothing is running: the log's own last
  // turn_end, read straight from disk, or "failed" if the last turn never
  // closed (the same outcome closeInterruptedTurn would write, without
  // writing it). No stopReason (nullopt) only when the task never ran a
  // turn at all, matching a live _skink/task that never had a turn_end to
  // report one from either.
  std::pair<std::string, std::optional<std::string>>
  idleTaskStatus(const std::string &key);
  // How a turn that never closed in the log did end: the stopReason saved with
  // its answer, or "failed" if no answer was saved. start is its turn_start.
  std::string unclosedEnding(const std::string &key, const json &start) const;
  // A session's status now, and its task log's identifier (empty if the
  // log can't be read): what session/list and the item list both report.
  std::pair<std::string, std::string> taskState(const std::string &key);
  static std::string taskStatusForStopReason(const std::string &stopReason);
  // The note saved in chats.json, and shown on replay, for a turn that
  // didn't finish; empty for end_turn. tool must already be sanitized. spoke:
  // part of an answer is above it.
  static std::string noteForStopReason(const std::string &stopReason,
                                       const std::string &tool = "",
                                       bool spoke = false);
  static json textUpdate(const std::string &text, const std::string &needsEyes);
  // The note as an update. For an answer that was cut short it also lets the
  // window offer to go on.
  static json noteUpdate(const std::string &stopReason, const std::string &note,
                         bool spoke);
  // What the turn that's ending did on pages, for the AI: its history keeps
  // nothing else of a turn that didn't finish, and it could do it all again.
  static std::string alreadyDone(const std::vector<std::string> &done);
  void logPageAction(Turn &turn, const std::string &key,
                     const std::string &line, bool starting);
  // A task log loaded fresh (never the live, busy session in this process)
  // can hold a turn no process is still running: a turn_start with no
  // matching turn_end. Closes it truthfully, once, before replaying: any
  // open permission to "expired", any tool call still pending to "failed",
  // then the turn itself to its unclosedEnding(). A no-op once the turn is
  // already closed, so loading the same session again writes nothing more.
  // Scans only events after the log's last turn_start, never the whole log.
  // Save the model's note before closing the log or binding live[key]/sid.
  void closeInterruptedTurn(TaskLog &task, const std::string &key,
                            const std::string &cwd);

  void send(json msg);
  void result(json id, json body = json::object());
  void errorReply(json id, int code, json data = nullptr);
  static json memoryErrorData(const MemoryRefusal &refusal);
  void update(const std::string &key, std::string type, json data);
  void serve(Provider *provider, const std::string &modelName);
  // peek is decided once by the caller (never re-derived here): a
  // session/load of the session currently busy running a turn in this
  // very process, for that same session. Any other combination of load
  // and busy must already have been refused before this is called.
  void openChat(Provider &provider, const json &p, bool load, bool peek,
               json id, const std::string &modelName);
  void run(Turn &turn, std::shared_ptr<Provider> judge, json id, std::string question,
           std::string visible, std::string recall, bool typed,
           bool userTyped, bool handedBack);
  void stop(Turn &turn);
  void stop(); // everything
  std::optional<bool> askWindow(Turn &turn, std::unique_lock<std::mutex> &lock,
                                const std::string &method, json params);
  void registerRecall(Turn &turn, const std::vector<std::string> &contents,
                      const json &receipts = json::array());
  json mcp(Turn &turn, std::string method, json params, long timeoutSeconds = 0);
  bool checkMovedOn(Turn &turn);
  json tools(Turn &turn);
  std::string refreshTools(Turn &turn);
  // Returns the resolved outcome ("allowed", "denied", "expired" or
  // "cancelled"), not just whether it was allowed, so a caller can attach
  // the same outcome to the live tool_call_update that replay's own
  // _meta.skink.permission already carries for the same call.
  std::string approve(Turn &turn, json tool);
  // The person took the page, so this call was left to them. `shown` goes
  // beside their words if they hand it back; it's never saved.
  // Whether a press nobody will be asked about is sure to do nothing big. A
  // question of its own, about that button alone: anything but a clear no asks.
  bool surelyHarmless(Turn &turn, const LivePage &page, const PageStep &step);
  bool notAskedFor(Turn &turn, const LivePage &page, const PageStep &step);
  bool asksBeforePress(const Turn &turn) const;
  bool pressable(const Turn &turn) const;
  bool wantsItDone(Turn &turn, const std::string &answer);
  bool saysItIsDone(Turn &turn, const std::string &answer);
  bool onlyTheSearch(Turn &turn, const std::string &answer);
  std::string afterUnchangedPress(Turn &turn, const std::string &answer);
  void leavePage(Turn &turn, const std::string &name, const json &args,
                 const std::string &site, const std::string &shown,
                 const std::string &page = "");
  // A yes to a question hands the page back.
  void pageReturned(Turn &turn);
  // The tool's result when the person wrote back instead of answering.
  // proposed: what was asked about. done: what had run before it.
  std::string repliedInstead(Turn &turn, const std::string &proposed,
                             const std::string &done = "");
  struct Page;
  std::unique_ptr<agent_cpp::Tool> page(Turn &turn, json definition);
  struct ToolOpen {
    std::string origin;
    bool approved = false;
  };
  std::string execute(Turn &turn, const std::string &name, const json &args,
                      const std::string &expectedEffect = {}, const json &indexed = nullptr,
                      ToolOpen *opening = nullptr, bool approvedOpen = false);
  // Clicking and typing, and how far to go on a site. Used where the agent
  // does the asking; the old window and other clients keep their own gate.
  struct PageResult {
    std::string text;
    bool failed = true;
    bool unmade = false; // sent back before anything was done or asked
    std::string seen; // the window's own words, if they ended it
    // The person took the page: where, and the steps that didn't happen.
    std::string leftOn, leftSteps;
    SkippedSteps leftNotice;
    // What a small model is spared from putting in its own words.
    std::string reply;
    std::optional<std::pair<std::string, ActingLevel>> level;
  };
  ActingLevel actingLevel(const Turn &turn, const std::string &origin) const;
  // permission is the person's answer, if they were asked. It's set at once, so
  // it's still known if the call then throws.
  PageResult actOnPage(Turn &turn, const json &call, const json &args,
                       std::string &permission, const std::string &link);
  PageResult setSiteLevel(Turn &turn, const json &call, const json &args,
                          std::string &permission);
  struct FrameRoute {
    std::string extension, resourceUri;
  };
  static std::optional<FrameRoute> frameRoute(const json &tool);
  struct FrameCall {
    std::thread worker;
    std::shared_ptr<std::atomic_bool> done;
  };
  std::vector<FrameCall> frames;
  std::atomic_bool framesStopped{false};
  void frame(json id, const std::string &method, const json &params);
  static json frameReply(const std::string &method, const json &params,
                         const json &result);
  void stopFrames();
  static std::pair<std::string, std::string> endpoint(const json &server);
};

// Whether two texts name the same person or thing, by a word they share.
bool shareSubject(const std::string &a, const std::string &b);
// Whether something typed is of a size to remember.
bool remembered(const std::string &text);
