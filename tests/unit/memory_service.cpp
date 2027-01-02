// One memory service, used by several tasks at once. Run by
// integration/memory_sharing.py, which makes the runtime.
#include "agent/check.h"
#include "memory/service.h"
#include "platform/platform.h"
#include <future>
#include <iostream>
using namespace std;
using namespace std::chrono_literals;
using json = nlohmann::json;

namespace {
const atomic_bool never{false};

// Answers with its own name, once let go.
struct Judge : Provider {
  mutex guard;
  vector<string> questions;
  atomic_bool held{false};
  explicit Judge(const string &name) : Provider(name, name, "", never) {}
  string start() override { return id; }
  common_chat_msg generate(const Generation &step) override {
    {
      lock_guard lock(guard);
      questions.push_back(step.messages.back().content);
    }
    while (held) {
      require(!*step.stop);
      this_thread::sleep_for(5ms);
    }
    common_chat_msg reply;
    reply.content = id;
    return reply;
  }
  size_t asked() {
    lock_guard lock(guard);
    return questions.size();
  }
};

void expect(bool ok, const string &what) {
  if (!ok)
    throw runtime_error(what);
  cout << "ok: " << what << endl;
}
template <class F> void until(F ready, const string &what) {
  const auto end = chrono::steady_clock::now() + 20s;
  while (!ready()) {
    if (chrono::steady_clock::now() > end)
      throw runtime_error("waited too long: " + what);
    this_thread::sleep_for(5ms);
  }
}
template <class E, class F> bool throws(F work) {
  try {
    work();
  } catch (const E &) {
    return true;
  } catch (...) {
  }
  return false;
}
} // namespace

int main(int argc, char **argv) try {
  require(argc == 3);
  const auto start = [&] {
    return make_shared<MemoryService>(never, nativePath(argv[1]),
                                      nativePath(argv[2]));
  };
  auto service = start();
  Judge first("first"), second("second");
  const auto recall = [&](const string &query, const atomic_bool &stop = never) {
    return service->call(first, stop, "recall", {{"query", query}});
  };
  const auto retain = [&](Judge &judge, const string &text,
                          const atomic_bool &stop = never) {
    return service->call(judge, stop, "retain", {{"content", text}});
  };
  const auto judged = [&](const string &text) {
    return recall("").at("saved").value(text, "not saved");
  };
  const json process = recall("").at("pid");

  // Without an answer to a note of which AI saw a memory, the service still works:
  // see the end of this process, below.
  service->seen(never, nullptr, {"silent"});
  const auto unanswered = chrono::steady_clock::now();
  // Every memory of a long chat is named, in calls of up to 1,000.
  vector<string> many;
  for (int i = 0; i < 2001; ++i)
    many.push_back(to_string(i));
  service->seen(never, nullptr, many, "chat");
  expect(recall("").at("seen") == json({1, 1000, 1000, 1}), "all of them are named");

  // A lookup is answered while a judge is held.
  first.held = true;
  auto save = async(launch::async, [&] { retain(first, "A cat."); });
  until([&] { return first.asked() == 1; }, "the judge");
  expect(service->isJudging(), "a save that's being judged is known");
  expect(recall("birds").at("query") == "birds" && service->isJudging(),
         "a lookup during a save");
  first.held = false;
  save.get();
  expect(judged("A cat.") == "first" && !service->isJudging(), "the save");

  // Two lookups at once: the one asked last is answered first.
  auto slow = async(launch::async, [&] { return recall("wait 1"); });
  this_thread::sleep_for(100ms);
  expect(recall("quick").at("query") == "quick", "the quick one gets its own");
  expect(slow.get().at("query") == "wait 1", "the slow one gets its own");

  // A lookup that's stopped, or late, ends alone. Its reply goes to nobody.
  atomic_bool stop{false};
  auto stopped = async(launch::async, [&] {
    return throws<CallStopped>([&] { recall("wait 1", stop); });
  });
  this_thread::sleep_for(100ms);
  stop = true;
  expect(stopped.get(), "a stopped lookup says so");
  expect(throws<CallLate>([&] { recall("wait 4"); }), "a late one says so");
  for (int i = 0; i < 20; ++i, this_thread::sleep_for(100ms))
    require(recall(to_string(i)).at("query") == to_string(i));
  expect(recall("").at("pid") == process, "the next ones get their own, "
                                          "from the same process");

  // A stopped save keeps its place until the service is done with it. What it
  // still asks goes to nobody, least of all to the next one's AI.
  stop = false;
  first.held = true;
  stopped = async(launch::async, [&] {
    return throws<CallStopped>([&] { retain(first, "A dog. ask twice", stop); });
  });
  until([&] { return first.asked() == 2; }, "the judge");
  stop = true;
  expect(stopped.get(), "a stopped save says so");
  expect(service->isJudging(), "it keeps its place");
  retain(second, "A boat.");
  expect(second.questions == vector<string>{"A boat."},
         "the next one's AI hears only about its own");
  expect(first.asked() == 2, "the stopped one's isn't asked again");
  expect(judged("A dog. ask twice") == "nobody" && judged("A boat.") == "second",
         "both are saved");
  // Stopped just before it was sent: the caller can do it again.
  const auto judgedWhenStopped = [&](const string &text) {
    try {
      retain(first, text, stop);
    } catch (const CallStopped &stopped) {
      return stopped.judged;
    }
    throw runtime_error("it wasn't stopped");
  };
  expect(!judgedWhenStopped("A hen."), "a save stopped before it was sent");
  expect(judged("A hen.") == "not saved", "it never was");
  // Stopped once its AI has answered: it may be saved, so never again.
  stop = false;
  first.held = false;
  auto late = async(launch::async,
                    [&] { return judgedWhenStopped("A fox. ask twice"); });
  this_thread::sleep_for(300ms);
  stop = true;
  expect(late.get(), "a save stopped after its AI answered says so");
  until([&] { return !service->isJudging(); }, "the reply to it");
  expect(judged("A fox. ask twice") != "not saved", "it was saved");

  this_thread::sleep_until(unanswered + 31s);
  expect(recall("").at("pid") == process, "a note without an answer ends nothing");

  // An answer that says no isn't the service's end. A stopped delete is.
  expect(throws<runtime_error>([&] { recall("refuse"); }) &&
             !service->hasEnded(), "a refusal ends nothing");
  stop = false;
  first.held = true;
  const auto before = first.asked();
  auto deletion = async(launch::async, [&] {
    return throws<CallStopped>([&] {
      service->call(first, stop, "delete", {{"query", "cat"}});
    });
  });
  until([&] { return first.asked() > before; }, "the judge");
  stop = true;
  expect(!deletion.get() && service->hasEnded(), "a stopped delete ends it");
  first.held = false;
  service->close();

  // Closing fails whatever waits, also for a judge's turn, and at once.
  service = start();
  stop = false;
  first.held = true;
  const auto asked = first.asked();
  vector<future<bool>> waiting;
  const auto wait = [&](auto work) {
    waiting.push_back(async(launch::async, [work] {
      return throws<runtime_error>(work);
    }));
  };
  wait([&] { retain(first, "A hat.", stop); });
  until([&] { return first.asked() > asked; }, "the judge");
  auto unsent = async(launch::async, [&] {
    return throws<CallUnsent>([&] { retain(second, "A coat."); });
  });
  wait([&] { recall("wait 2"); });
  this_thread::sleep_for(200ms);
  const auto began = chrono::steady_clock::now();
  service->close();
  stop = true; // as the session does for a judge that's still answering
  for (auto &one : waiting)
    require(one.get());
  expect(unsent.get(), "a save that was never sent says so");
  expect(chrono::steady_clock::now() - began < 5s, "closing ends all that waits");
  expect(throws<runtime_error>([&] { recall("birds"); }), "and what comes after");

  // A process that dies fails its callers too.
  first.held = false;
  service = start();
  expect(throws<runtime_error>([&] { recall("crash"); }) && service->hasEnded(),
         "a crash");
  return 0;
} catch (const exception &error) {
  cerr << "failed: " << error.what() << endl;
  return 1;
}
