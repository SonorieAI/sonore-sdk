// SPDX-License-Identifier: Apache-2.0
// The three modules the reference ships that an audio plugin rarely reaches
// for -- video, analytics, and (in box2d_renderer_test.cpp) Box2D -- tested
// with real numbers rather than "it compiled".
//
//   ANALYTICS   nothing is sent by default; batching, backoff, rate limiting
//               and the queue bound, driven by a FAKE clock so no test
//               sleeps; the unsent-events file written, restored (and
//               deleted), including the .tmp a crash leaves; a real thread
//               delivering through a real send; ButtonTracker on Button and
//               IconButton, toggles included.
//   VIDEO       (Windows) Media Foundation's own encoder writes a 1-second
//               160x120 H.264 file with an AAC soundtrack: 30 synthetic
//               frames, red then green then blue, with a white/black
//               corner pattern that a flip in either axis would move. It is
//               decoded back and checked: frame count, size, the colour of
//               known frames, timestamps, exact seeks, the soundtrack's
//               length and pitch. Then VideoComponent plays it at 4x on its
//               clock and the frames it shows are read back as colours.
//               And small files ffmpeg wrote, of kinds Windows has no encoder
//               for: pictures out of order, low rates, Matroska, surround.
//   CAMERA      enumeration and every refusal path. This machine has no
//               camera, which is said in the output rather than implied by
//               a pass: a camera that IS present is opened and must deliver
//               a frame.
//
// Everything Windows-only says SKIPPED elsewhere; the Apple branch of
// gfx/video.h runs on macOS as well, on a file AVFoundation wrote.
#include <sonore/analytics.h>
#include <sonore/gfx/button_tracker.h>
#include <sonore/gfx/video.h>
#include <sonore/gfx/widgets.h>
#include <sonore/gfx/widgets2.h>

#include "mp4_files.h"
#include "video_test_file.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace sonore;
using namespace sonore::gfx;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++failures;
}

std::string tempPath(const std::string& leaf) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path p =
      std::filesystem::temp_directory_path() / std::filesystem::u8path("sonore-modules-" + std::to_string(stamp) + "-" + leaf);
  return p.u8string();
}

bool fileExists(const std::string& path) {
  std::FILE* f = pathio::open(path.c_str(), "rb");
  if (!f) return false;
  std::fclose(f);
  return true;
}

// ═════════════════════════════════════════════════════════════════════════════
// Analytics
// ═════════════════════════════════════════════════════════════════════════════

struct RecordingDestination : AnalyticsDestination {
  std::vector<AnalyticsEvent> events;
  void logEvent(const AnalyticsEvent& e) override { events.push_back(e); }
};

struct FakeSender : ThreadedAnalyticsDestination {
  explicit FakeSender(Settings s) : ThreadedAnalyticsDestination(std::move(s)) {}
  ~FakeSender() override { stopAnalyticsThread(); }

  std::mutex m;
  std::vector<std::vector<AnalyticsEvent>> batches;
  bool fail = false;
  bool throwIt = false;
  std::atomic<int> attempts{0};
  std::atomic<int> stopCalls{0};

  size_t deliveredCount() {
    std::lock_guard<std::mutex> l(m);
    size_t n = 0;
    for (auto& b : batches) n += b.size();
    return n;
  }

protected:
  bool logBatchedEvents(const std::vector<AnalyticsEvent>& batch) override {
    ++attempts;
    if (throwIt) throw std::runtime_error("network on fire");
    std::lock_guard<std::mutex> l(m);
    if (fail) return false;
    batches.push_back(batch);
    return true;
  }
  void stopLoggingEvents() override { ++stopCalls; }
};

AnalyticsEvent makeEvent(const std::string& name) {
  AnalyticsEvent e;
  e.name = name;
  e.timestamp = 1700000000.25;
  return e;
}

void testAnalyticsCore() {
  std::printf("\nAnalytics\n");
  // The privacy promise, checked: the shared instance starts with nowhere to
  // send anything, so logging is a no-op until a plugin adds a destination.
  check(Analytics::instance().numDestinations() == 0, "the shared instance has NO destinations by default");
  Analytics::instance().logEvent("ignored", {{"k", "v"}});
  check(&Analytics::instance() == &Analytics::instance(), "instance() is one object");

  Analytics a;
  a.logEvent("dropped before any destination");
  auto* rec = static_cast<RecordingDestination*>(a.addDestination(std::unique_ptr<AnalyticsDestination>(new RecordingDestination())));
  check(a.numDestinations() == 1 && rec != nullptr, "a destination is added and handed back");
  check(a.addDestination(nullptr) == nullptr && a.numDestinations() == 1, "a null destination is ignored");
  a.setClock([]() { return 1234.5; });
  a.setUserId("user-7");
  a.setUserProperties({{"plan", "pro"}, {"os", "win"}});
  a.logEvent("preset_saved", {{"bank", "A"}, {"slot", "3"}}, 2);
  check(rec->events.size() == 1, "an event reaches the destination");
  if (!rec->events.empty()) {
    const AnalyticsEvent& e = rec->events[0];
    check(e.name == "preset_saved" && e.eventType == 2, "with its name and type");
    check(e.parameters.size() == 2 && e.parameters.at("slot") == "3", "and its parameters");
    check(e.userId == "user-7" && e.userProperties.at("plan") == "pro", "and the user it was logged for");
    check(e.timestamp == 1234.5, "and the clock's timestamp");
  }
  a.setUserId("user-8");
  check(rec->events[0].userId == "user-7", "a later user id does not rewrite an event already logged");
  a.setSuspended(true);
  a.logEvent("while suspended");
  check(rec->events.size() == 1 && a.isSuspended(), "a suspended Analytics drops events");
  a.setSuspended(false);
  a.logEvent("after");
  check(rec->events.size() == 2, "and resumes when unsuspended");
  check(a.removeDestination(rec) && a.numDestinations() == 0, "a destination can be removed");
  check(!a.removeDestination(rec), "and removing it twice says so");
}

void testThreadedBatching() {
  std::printf("\nThreadedAnalyticsDestination: batching, on a fake clock\n");
  double now = 100.0;
  ThreadedAnalyticsDestination::Settings s;
  s.batchPeriodMs = 1000;
  s.maxBatchSize = 3;
  s.maxEventsPerMinute = 0.0;
  FakeSender d(s);
  d.setClock([&]() { return now; });
  for (int i = 0; i < 7; ++i) d.logEvent(makeEvent("e" + std::to_string(i)));
  check(d.numPendingEvents() == 7, "seven events queue");
  now = 100.5;
  check(d.processPendingEvents() == 0, "nothing is sent before one batch period has passed");
  now = 101.0;
  check(d.processPendingEvents() == 3, "at one period, a batch of maxBatchSize goes");
  check(d.processPendingEvents() == 0, "and the next waits another period");
  now = 102.0;
  check(d.processPendingEvents() == 3, "then the next three");
  now = 103.0;
  check(d.processPendingEvents() == 1, "then the last one");
  now = 104.0;
  check(d.processPendingEvents() == 0, "an empty queue sends nothing");
  bool ordered = d.batches.size() == 3;
  int expect = 0;
  for (auto& b : d.batches)
    for (auto& e : b) ordered = ordered && e.name == "e" + std::to_string(expect++);
  check(ordered && expect == 7, "in order, oldest first");
  check(d.counters().delivered == 7, "delivered is counted");
}

/** Another thread's processPendingEvents() is in a send that takes its time.
 *  The destination's own thread has nothing to do until it returns; it asked
 *  whether the next one was due as fast as it could for as long as that took. */
void testThreadedWaitsForASend() {
  std::printf("\nThreadedAnalyticsDestination: its thread while another one sends\n");
  struct SlowSender : ThreadedAnalyticsDestination {
    explicit SlowSender(Settings s) : ThreadedAnalyticsDestination(std::move(s)) {}
    ~SlowSender() override { stopAnalyticsThread(); }
    std::atomic<bool> inSend{false}, letGo{false};
    std::atomic<int> sent{0};

  protected:
    bool logBatchedEvents(const std::vector<AnalyticsEvent>&) override {
      inSend = true;
      while (!letGo.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      ++sent;
      return true;
    }
  };
  ThreadedAnalyticsDestination::Settings s;
  s.batchPeriodMs = 1000;
  std::atomic<double> now{0.0};
  std::atomic<long> asked{0};
  SlowSender d(s);
  d.setClock([&]() {
    ++asked;
    return now.load();
  });
  d.logEvent(makeEvent("first"));
  now = 2.0;
  std::thread window([&] { d.processPendingEvents(); });
  while (!d.inSend.load()) std::this_thread::yield();
  d.startAnalyticsThread();
  now = 4.0; // the thread's first send is due, and the other one still going
  std::this_thread::sleep_for(std::chrono::milliseconds(300)); // past its longest wait
  asked = 0;
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const long during = asked.load();
  char what[160];
  std::snprintf(what, sizeof what, "it sleeps while another thread's send is on its way: asked the time %ld times in 0.3 s", during);
  check(during < 50, what);
  d.logEvent(makeEvent("second"));
  d.letGo = true;
  window.join();
  now = 6.0;
  for (int i = 0; i < 500 && d.sent.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  check(d.sent.load() == 2, "and makes the next send itself once that one is over");
}

void testThreadedRetry() {
  std::printf("\nThreadedAnalyticsDestination: retry with backoff\n");
  double now = 0.0;
  ThreadedAnalyticsDestination::Settings s;
  s.batchPeriodMs = 1000;
  s.maxBatchSize = 10;
  s.maxRetryDelayMs = 8000;
  s.maxEventsPerMinute = 0.0;
  FakeSender d(s);
  d.setClock([&]() { return now; });
  d.fail = true;
  d.logEvent(makeEvent("a"));
  d.logEvent(makeEvent("b"));
  now = 1.0;
  check(d.processPendingEvents() == -1, "a failed send reports -1");
  check(d.numPendingEvents() == 2, "and keeps the batch");
  check(std::fabs(d.currentRetryDelaySeconds() - 2.0) < 1e-9 && std::fabs(d.nextAttemptTime() - 3.0) < 1e-9,
        "the first retry waits two periods");
  now = 2.9;
  check(d.processPendingEvents() == 0, "not before then");
  now = 3.0;
  check(d.processPendingEvents() == -1 && std::fabs(d.nextAttemptTime() - 7.0) < 1e-9, "then four");
  now = 7.0;
  check(d.processPendingEvents() == -1 && std::fabs(d.nextAttemptTime() - 15.0) < 1e-9, "then eight (the cap)");
  now = 15.0;
  check(d.processPendingEvents() == -1 && std::fabs(d.nextAttemptTime() - 23.0) < 1e-9, "and stays at the cap");
  d.logEvent(makeEvent("c"));
  d.fail = false;
  now = 23.0;
  check(d.processPendingEvents() == 3, "once the send works, everything goes");
  check(d.batches.size() == 1 && d.batches[0].size() == 3 && d.batches[0][0].name == "a" &&
            d.batches[0][1].name == "b" && d.batches[0][2].name == "c",
        "retried events keep their place ahead of newer ones");
  check(std::fabs(d.currentRetryDelaySeconds() - 1.0) < 1e-9 && std::fabs(d.nextAttemptTime() - 24.0) < 1e-9,
        "and success resets the wait to one period");
  check(d.counters().failedAttempts == 4, "four failed attempts were counted");

  d.throwIt = true;
  d.logEvent(makeEvent("d"));
  now = 24.0;
  check(d.processPendingEvents() == -1 && d.numPendingEvents() == 1, "a send that THROWS is a failure, not a crash");
  d.throwIt = false;
}

void testRateAndBound() {
  std::printf("\nThreadedAnalyticsDestination: rate limit and queue bound\n");
  double now = 0.0;
  ThreadedAnalyticsDestination::Settings s;
  s.maxEventsPerMinute = 60.0;
  s.maxQueuedEvents = 1000;
  FakeSender d(s);
  d.setClock([&]() { return now; });
  for (int i = 0; i < 100; ++i) d.logEvent(makeEvent("burst"));
  check(d.numPendingEvents() == 60, "a burst is cut off at a minute's worth (60)");
  check(d.counters().droppedRateLimited == 40, "and the 40 dropped are counted");
  now = 30.0;
  for (int i = 0; i < 40; ++i) d.logEvent(makeEvent("later"));
  check(d.numPendingEvents() == 90, "thirty seconds later, thirty more are allowed");
  now = 29.0; // a clock that goes backwards refills nothing
  d.logEvent(makeEvent("backwards"));
  check(d.numPendingEvents() == 90, "a clock running backwards grants no tokens");

  ThreadedAnalyticsDestination::Settings b;
  b.maxEventsPerMinute = 0.0;
  b.maxQueuedEvents = 5;
  FakeSender bounded(b);
  for (int i = 0; i < 8; ++i) bounded.logEvent(makeEvent("q" + std::to_string(i)));
  check(bounded.numPendingEvents() == 5 && bounded.counters().droppedQueueFull == 3,
        "past maxQueuedEvents the oldest are dropped and counted");
}

/** The file at `path`, held by another program for as long as this lives: not
 *  to be opened, or, with `reads`, only not to be deleted. */
struct HeldFile {
#if defined(_WIN32)
  HANDLE handle;
  HeldFile(const std::string& path, bool reads)
      : handle(CreateFileW(pathio::widenPath(path.c_str()).c_str(), GENERIC_READ,
                           reads ? FILE_SHARE_READ | FILE_SHARE_WRITE : 0, nullptr, OPEN_EXISTING, 0, nullptr)) {}
  ~HeldFile() { CloseHandle(handle); }
#else
  // Nothing holds a file here, but it can be one that may not be read. One
  // that may not be deleted is its folder's doing.
  std::filesystem::path what;
  std::filesystem::perms was;
  HeldFile(const std::string& path, bool reads) : what(path) {
    if (reads) what = what.parent_path();
    was = std::filesystem::status(what).permissions();
    std::filesystem::permissions(what, reads ? std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec
                                             : std::filesystem::perms::none);
  }
  ~HeldFile() { std::filesystem::permissions(what, was); }
#endif
  HeldFile(const HeldFile&) = delete;
  HeldFile& operator=(const HeldFile&) = delete;
};

/** More than one at the file: two copies of a plugin, or a virus scanner. */
void testSharedEventsFile() {
  const std::string folder = tempPath("shared");
  std::filesystem::create_directory(std::filesystem::u8path(folder));
  const std::string file = folder + "/events.json";
  ThreadedAnalyticsDestination::Settings s;
  s.unsentEventsFile = file;
  s.batchPeriodMs = 60000;
  s.maxQueuedEvents = 5;
  // What the next session finds, by name.
  const auto next = [&] {
    std::string names;
    for (const std::string& each : {file, file + ".tmp"}) {
      std::string text;
      if (std::FILE* f = pathio::open(each.c_str(), "rb")) {
        char buf[8192];
        text.assign(buf, std::fread(buf, 1, sizeof buf, f));
        std::fclose(f);
      }
      std::deque<AnalyticsEvent> found;
      ThreadedAnalyticsDestination::parseEvents(text, found, 100);
      for (const AnalyticsEvent& e : found) names += e.name + " ";
    }
    return names;
  };
  const auto clean = [&] {
    pathio::remove(file.c_str());
    pathio::remove((file + ".tmp").c_str());
  };
  clean();
  {
    FakeSender a(s), b(s);
    a.startAnalyticsThread();
    b.startAnalyticsThread();
    a.logEvent(makeEvent("a"));
    b.logEvent(makeEvent("b"));
    a.stopAnalyticsThread();
    b.stopAnalyticsThread();
    check(next() == "a b ", "two that share the file each leave their events, whichever stops last");
  }
  clean();
  {
    FakeSender a(s), b(s);
    a.startAnalyticsThread();
    b.startAnalyticsThread();
    for (int i = 0; i < 4; ++i) a.logEvent(makeEvent("a" + std::to_string(i)));
    for (int i = 0; i < 3; ++i) b.logEvent(makeEvent("b" + std::to_string(i)));
    a.stopAnalyticsThread();
    b.stopAnalyticsThread();
    check(next() == "a2 a3 b0 b1 b2 " && b.counters().droppedQueueFull == 2,
          "...up to as many as one may hold, the oldest going first");
  }
  clean();
  {
    FakeSender monday(s);
    monday.logEvent(makeEvent("monday"));
  }
  {
    FakeSender tuesday(s);
    {
      const HeldFile scanner(file, false);
      tuesday.startAnalyticsThread();
    }
    tuesday.logEvent(makeEvent("tuesday"));
  }
  check(next() == "monday tuesday ", "a file that cannot be opened at the start is not taken for none");
  {
    FakeSender wednesday(s);
    const HeldFile scanner(file, false);
    wednesday.logEvent(makeEvent("wednesday"));
    wednesday.stopAnalyticsThread();
  }
  check(next() == "monday tuesday wednesday ", "nor one that cannot be at the stop, and nothing is lost");
  {
    FakeSender thursday(s);
    size_t queued = 0;
    {
      const HeldFile scanner(file, true);
      thursday.startAnalyticsThread();
      queued = thursday.numPendingEvents();
    }
    const std::string left = next();
    const bool there = left.find("monday tuesday ") == 0;
    check(there ? queued <= 1 : queued == 3, "events of a file that cannot be deleted are not queued as well");
  }
  clean();
  {
    // Kept under both names, more than the queue has room for.
    int n = 0;
    for (const std::string& each : {file, file + ".tmp"}) {
      std::deque<AnalyticsEvent> kept;
      for (int i = 0; i < 4; ++i) kept.push_back(makeEvent("e" + std::to_string(n++)));
      const std::string text = ThreadedAnalyticsDestination::serialiseEvents(kept);
      pathio::writeWhole(each.c_str(), text.data(), text.size());
    }
    FakeSender friday(s);
    friday.startAnalyticsThread();
    friday.stopAnalyticsThread();
    check(next() == "e3 e4 e5 e6 e7 " && friday.counters().droppedQueueFull == 3,
          "of more than the queue holds in the two files the oldest go, and are counted");
  }
  clean();
  std::error_code ec;
  std::filesystem::remove(std::filesystem::u8path(folder), ec);
}

void testPersistence() {
  std::printf("\nThreadedAnalyticsDestination: unsent events across sessions\n");
  // A non-ASCII name, as UTF-8 bytes: the file goes through path_io.h.
  const std::string file = tempPath("analytics-\xc3\xa9v\xc3\xa9nements.json");
  std::vector<AnalyticsEvent> originals;
  {
    ThreadedAnalyticsDestination::Settings s;
    s.unsentEventsFile = file;
    s.maxEventsPerMinute = 0.0;
    FakeSender d(s);
    d.fail = true;
    for (int i = 0; i < 4; ++i) {
      AnalyticsEvent e = makeEvent("session1-" + std::to_string(i));
      e.eventType = i - 1;
      e.timestamp = 1700000000.0 + i * 0.125;
      e.parameters = {{"quote", "say \"hi\""}, {"newline", "a\nb"}, {"utf8", "\xc3\xa9\xe4\xb8\xad"}};
      e.userId = "u";
      e.userProperties = {{"tier", std::to_string(i)}};
      originals.push_back(e);
      d.logEvent(e);
    }
    d.stopAnalyticsThread(); // no thread ever ran: the queue is saved anyway
    check(d.counters().saved == 4, "stopping saves the four unsent events");
  }
  check(fileExists(file), "to the unsent-events file");
  {
    ThreadedAnalyticsDestination::Settings s;
    s.unsentEventsFile = file;
    s.batchPeriodMs = 10;
    FakeSender d(s);
    check(d.startAnalyticsThread(), "a new session starts its thread");
    check(!d.startAnalyticsThread(), "starting twice says so");
    check(d.counters().restored == 4, "and restores the four");
    check(!fileExists(file), "deleting the file it restored them from");
    for (int i = 0; i < 200 && d.deliveredCount() < 4; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    d.stopAnalyticsThread();
    check(d.deliveredCount() == 4, "the thread delivers them");
    bool same = d.batches.size() >= 1;
    size_t k = 0;
    for (auto& batch : d.batches)
      for (auto& e : batch) same = same && k < originals.size() && e == originals[k++];
    check(same && k == 4, "byte for byte as they were logged, in order");
    check(d.stopCalls.load() >= 1, "stopLoggingEvents is called when stopping");
    check(!fileExists(file), "nothing left unsent leaves no file behind");
  }
  // The .tmp a crash between write and rename leaves is restored too.
  {
    std::deque<AnalyticsEvent> one{makeEvent("from-the-crash")};
    const std::string text = ThreadedAnalyticsDestination::serialiseEvents(one);
    std::FILE* f = pathio::open((file + ".tmp").c_str(), "wb");
    if (f) {
      std::fwrite(text.data(), 1, text.size(), f);
      std::fclose(f);
    }
    ThreadedAnalyticsDestination::Settings s;
    s.unsentEventsFile = file;
    FakeSender d(s);
    d.startAnalyticsThread();
    check(d.counters().restored == 1 && !fileExists(file + ".tmp"), "a leftover .tmp is restored and removed");
    d.fail = true;
    d.stopAnalyticsThread();
    check(fileExists(file), "and saved again when it still could not be sent");
  }
  // Saved while something else has the last session's file open. Windows would
  // neither delete it nor rename over it, and the events were dropped.
  {
    std::FILE* reader = pathio::open(file.c_str(), "rb");
    std::thread other([reader] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (reader) std::fclose(reader);
    });
    ThreadedAnalyticsDestination::Settings s;
    s.unsentEventsFile = file;
    FakeSender d(s);
    d.fail = true;
    d.logEvent(makeEvent("while-read"));
    d.stopAnalyticsThread();
    other.join();
    std::string kept;
    if (std::FILE* f = pathio::open(file.c_str(), "rb")) {
      char buf[4096];
      kept.assign(buf, std::fread(buf, 1, sizeof buf, f));
      std::fclose(f);
    }
    std::deque<AnalyticsEvent> back;
    ThreadedAnalyticsDestination::parseEvents(kept, back, 100);
    check(reader && d.counters().saved == 2 && back.size() == 2 && back[0].name == "from-the-crash" &&
              back[1].name == "while-read",
          "events are kept, after the last session's, when its file is open elsewhere");
  }
  pathio::remove(file.c_str());
  // Stopped, started and stopped again in one session with no way out: a
  // destination that runs while an editor is open. The second stop wrote its
  // own events over the ones the first had saved.
  {
    ThreadedAnalyticsDestination::Settings s;
    s.unsentEventsFile = file;
    s.batchPeriodMs = 60000;
    FakeSender d(s);
    d.fail = true;
    d.startAnalyticsThread();
    d.logEvent(makeEvent("first"));
    d.stopAnalyticsThread();
    d.stopAnalyticsThread(); // nothing new: the file is left alone
    check(d.counters().saved == 1 && fileExists(file), "a second stop in a row does not save the same events again");
    d.startAnalyticsThread();
    check(d.numPendingEvents() == 1 && d.counters().restored == 1, "a start after a stop has the events the stop saved");
    d.logEvent(makeEvent("second"));
    d.stopAnalyticsThread();
    d.logEvent(makeEvent("third"));
    d.stopAnalyticsThread(); // not started in between
    FakeSender next(s);
    next.fail = true;
    next.startAnalyticsThread();
    check(next.numPendingEvents() == 3, "and the next session has the events of all three stops");
  }
  pathio::remove(file.c_str());

  testSharedEventsFile();

  // The parser, on what it must refuse and what it must keep.
  std::deque<AnalyticsEvent> out;
  size_t skipped = 0;
  check(!ThreadedAnalyticsDestination::parseEvents("", out, 100), "empty text is refused");
  check(!ThreadedAnalyticsDestination::parseEvents("not json", out, 100), "non-JSON is refused");
  check(!ThreadedAnalyticsDestination::parseEvents("{\"format\":\"other\",\"version\":1,\"events\":[]}", out, 100),
        "another format is refused");
  check(!ThreadedAnalyticsDestination::parseEvents(
            "{\"format\":\"sonore-analytics-events\",\"version\":2,\"events\":[]}", out, 100),
        "a version from the future is refused");
  const char* mixed =
      "{\"format\":\"sonore-analytics-events\",\"version\":1,\"events\":["
      "{\"name\":\"good\",\"time\":5,\"type\":1},"
      "{\"name\":\"\",\"time\":5},"
      "{\"name\":\"no time\"},"
      "{\"name\":\"bad type\",\"time\":1,\"type\":1.5},"
      "{\"name\":\"huge type\",\"time\":1,\"type\":1e300},"
      "{\"name\":\"bad param\",\"time\":1,\"parameters\":{\"k\":3}},"
      "7,"
      "{\"name\":\"also good\",\"time\":6,\"parameters\":{\"a\":\"b\"}}]}";
  check(ThreadedAnalyticsDestination::parseEvents(mixed, out, 100, &skipped), "a file with bad records is read");
  check(out.size() == 2 && out[0].name == "good" && out[1].name == "also good" && skipped == 6,
        "keeping the two good events and skipping the six bad ones");
  out.clear();
  check(ThreadedAnalyticsDestination::parseEvents(mixed, out, 1) && out.size() == 1, "maxEvents caps what is read");
}

void testRealThread() {
  std::printf("\nThreadedAnalyticsDestination: a real thread, through Analytics\n");
  Analytics a;
  ThreadedAnalyticsDestination::Settings s;
  s.batchPeriodMs = 20;
  s.maxBatchSize = 2;
  auto* d = static_cast<FakeSender*>(a.addDestination(std::unique_ptr<AnalyticsDestination>(new FakeSender(s))));
  check(d->startAnalyticsThread() && d->isThreadRunning(), "the thread starts");
  for (int i = 0; i < 5; ++i) a.logEvent("click", {{"n", std::to_string(i)}});
  const auto start = std::chrono::steady_clock::now();
  while (d->deliveredCount() < 5 && std::chrono::steady_clock::now() - start < std::chrono::seconds(3))
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  check(d->deliveredCount() == 5, "five events arrive through the thread");
  check(d->batches.size() >= 3, "in batches of at most two");
  a.removeAllDestinations(); // joins the thread: the destination is destroyed here
  check(a.numDestinations() == 0, "removing the destination stops it");
}

// ═════════════════════════════════════════════════════════════════════════════
// ButtonTracker
// ═════════════════════════════════════════════════════════════════════════════

template <typename B>
void click(B& b) {
  MouseEvent e;
  e.position = {5.0f, 5.0f};
  e.downPosition = e.position;
  b.mouseDown(e);
  b.mouseUp(e);
}

void testButtonTracker() {
  std::printf("\nButtonTracker\n");
  Analytics a;
  auto* rec = static_cast<RecordingDestination*>(a.addDestination(std::unique_ptr<AnalyticsDestination>(new RecordingDestination())));

  Button button("Save");
  button.setBounds({0.0f, 0.0f, 40.0f, 20.0f});
  int handled = 0;
  button.onClick = [&]() { ++handled; };
  {
    ButtonTracker tracker(button, "save_clicked", {{"where", "toolbar"}}, 3, &a);
    click(button);
    check(rec->events.size() == 1 && handled == 1, "a click logs one event and still runs the button's handler");
    if (!rec->events.empty()) {
      check(rec->events[0].name == "save_clicked" && rec->events[0].eventType == 3,
            "named and typed as the tracker was told");
      check(rec->events[0].parameters.count("where") == 1 && rec->events[0].parameters.count("ButtonState") == 0,
            "with its parameters, and no on/off state on a push button");
    }
    KeyPress enter;
    enter.keyCode = KeyPress::Return;
    button.keyPressed(enter);
    check(rec->events.size() == 2 && handled == 2, "a keyboard press is a click too");
    MouseEvent outside;
    outside.position = {100.0f, 100.0f};
    button.mouseDown(MouseEvent{});
    button.mouseUp(outside);
    check(rec->events.size() == 2, "a press released outside (a cancel) logs nothing");
    check(tracker.clicksTracked() == 2, "the tracker counted two clicks");
  }
  click(button);
  check(rec->events.size() == 2 && handled == 3, "a destroyed tracker logs nothing, and the handler still runs");

  Button toggle("Bypass");
  toggle.setBounds({0.0f, 0.0f, 40.0f, 20.0f});
  toggle.setToggleable(true);
  ButtonTracker toggleTracker(toggle, "bypass", {}, 0, &a);
  click(toggle);
  click(toggle);
  check(rec->events.size() == 4 && rec->events[2].parameters.at("ButtonState") == "On" &&
            rec->events[3].parameters.at("ButtonState") == "Off",
        "a toggle reports the state the click left it in: On, then Off");

  IconButton icon;
  icon.setBounds({0.0f, 0.0f, 20.0f, 20.0f});
  ButtonTracker iconTracker(icon, "icon", {}, 0, &a);
  click(icon);
  check(rec->events.size() == 5 && rec->events[4].name == "icon", "an IconButton is tracked the same way");

  // The handler that destroys its own button: the tracker logs first and
  // touches nothing afterwards (ASan is the real check here).
  auto* doomed = new Button("Close");
  doomed->setBounds({0.0f, 0.0f, 40.0f, 20.0f});
  doomed->onClick = [&doomed]() {
    delete doomed;
    doomed = nullptr;
  };
  {
    ButtonTracker closer(*doomed, "close", {}, 0, &a);
    click(*doomed);
  }
  check(doomed == nullptr && rec->events.size() == 6 && rec->events[5].name == "close",
        "a handler that deletes its own button is logged first, and nothing touches it after");
}

// ═════════════════════════════════════════════════════════════════════════════
// Video
// ═════════════════════════════════════════════════════════════════════════════

#if defined(_WIN32) || defined(__APPLE__)

/** Let some time go by, as an editor would: AVPlayer talks to its thread
 *  through the run loop. */
void idle(int ms) {
#if defined(__APPLE__)
  using namespace detail::avf;
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  do {
    const Pool pool;
    send<BOOL>(send<id>(classNamed("NSRunLoop"), "currentRunLoop"), "runMode:beforeDate:",
               nsString("kCFRunLoopDefaultMode"),
               send<id>(classNamed("NSDate"), "dateWithTimeIntervalSinceNow:", 0.001));
  } while (std::chrono::steady_clock::now() < until);
#else
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
}

// The generated file's shape: see video_test_file.h.
constexpr int kVideoW = video_fixture::kWidth, kVideoH = video_fixture::kHeight;
constexpr int kFrames = video_fixture::kFrames, kAudioRate = video_fixture::kAudioRate;

enum class Hue { Red, Green, Blue, Other };

Hue hueOf(PremulColour c) {
  if (c.r > 150 && c.g < 90 && c.b < 90) return Hue::Red;
  if (c.g > 150 && c.r < 90 && c.b < 90) return Hue::Green;
  if (c.b > 150 && c.r < 90 && c.g < 90) return Hue::Blue;
  return Hue::Other;
}

Hue expectedHue(int frame) {
  const int band = video_fixture::bandColour(frame);
  return band == 0 ? Hue::Red : (band == 1 ? Hue::Green : Hue::Blue);
}

const char* hueName(Hue h) {
  switch (h) {
    case Hue::Red: return "red";
    case Hue::Green: return "green";
    case Hue::Blue: return "blue";
    default: return "other";
  }
}

/** The corner pattern: top-left quarter white, top-right black, bottom band
 *  black. Read away from the edges, where chroma subsampling blurs nothing. */
bool patternUpright(const Bitmap& f) {
  const PremulColour tl = f.pixelAt(f.width() / 4, f.height() / 8);
  const PremulColour tr = f.pixelAt(f.width() * 3 / 4, f.height() / 8);
  const PremulColour bottom = f.pixelAt(f.width() / 2, f.height() * 15 / 16);
  return tl.r > 200 && tl.g > 200 && tl.b > 200 && tr.r < 50 && tr.g < 50 && tr.b < 50 && bottom.r < 50 &&
         bottom.g < 50 && bottom.b < 50;
}

Hue middleHue(const Bitmap& f) { return hueOf(f.pixelAt(f.width() / 2, f.height() / 2)); }

/** Crossings of zero going up, per second: a pitch estimate good to a few Hz
 *  over half a second of a clean sine. */
double pitchOf(const std::vector<float>& mono, int rate) {
  int crossings = 0;
  size_t first = 0, last = 0;
  for (size_t i = 1; i < mono.size(); ++i)
    if (mono[i - 1] < 0.0f && mono[i] >= 0.0f) {
      if (crossings == 0) first = i;
      last = i;
      ++crossings;
    }
  if (crossings < 2) return 0.0;
  return (double) (crossings - 1) * rate / (double) (last - first);
}

void testVideoReader(const std::string& file) {
  std::printf("\nVideoReader, on the generated file\n");
  VideoReader reader;
  std::string error;
  check(reader.open(file, &error), "opens the H.264 + AAC file it was handed");
  if (!reader.isOpen()) {
    std::printf("       %s\n", error.c_str());
    return;
  }
  std::printf("       %dx%d, %.3f s, %.2f fps, audio %s\n", reader.width(), reader.height(), reader.duration(),
              reader.frameRate(), reader.hasAudio() ? "yes" : "no");
  check(reader.width() == kVideoW && reader.height() == kVideoH,
        "the visible size is 160x120 (H.264 decodes 128 rows; the aperture crops it)");
  check(std::fabs(reader.duration() - 1.0) < 0.1, "the duration is one second");
  check(std::fabs(reader.frameRate() - 30.0) < 0.5, "at thirty frames a second");
  check(reader.hasAudio(), "and it has a soundtrack");

  Bitmap frame;
  double t = -1.0, previous = -1.0;
  int count = 0;
  bool hues = true, upright = true, monotonic = true;
  double t15 = -1.0;
  while (reader.readFrame(frame, &t)) {
    if (frame.width() != kVideoW || frame.height() != kVideoH) hues = false;
    if (middleHue(frame) != expectedHue(count)) {
      if (hues)
        std::printf("       frame %d: %s, expected %s\n", count, hueName(middleHue(frame)), hueName(expectedHue(count)));
      hues = false;
    }
    if (!patternUpright(frame)) upright = false;
    if (t <= previous) monotonic = false;
    if (count == 15) t15 = t;
    previous = t;
    ++count;
  }
  std::printf("       %d frames decoded\n", count);
  check(reader.lastError().empty(), "to a clean end, with no error");
  check(count == kFrames, "thirty frames, as written");
  check(hues, "every frame the colour it was written in: ten red, ten green, ten blue");
  check(upright, "the right way up and the right way round (a flip in either axis moves the white corner)");
  check(monotonic, "timestamps increase");
  check(std::fabs(t15 - 0.5) < 0.005, "frame 15 is stamped 0.5 s");

  check(reader.seek(0.5) && reader.readFrame(frame, &t), "a seek to 0.5 s");
  check(std::fabs(t - 0.5) < 0.005 && middleHue(frame) == Hue::Green, "lands exactly on frame 15, green");
  check(reader.seek(0.9) && reader.readFrame(frame, &t) && std::fabs(t - 0.9) < 0.005 && middleHue(frame) == Hue::Blue,
        "0.9 s is frame 27, blue");
  check(reader.seek(0.0) && reader.readFrame(frame, &t) && t < 0.005 && middleHue(frame) == Hue::Red,
        "back to 0 is frame 0, red");

  // The soundtrack, at the rate it was written and resampled.
  check(reader.setAudioFormat(kAudioRate, 2) && reader.audioSampleRate() == kAudioRate && reader.audioChannels() == 2,
        "the soundtrack decodes as 48 kHz stereo float");
  reader.seekAudio(0.0);
  std::vector<float> all, chunk(4096 * 2);
  size_t got = 0;
  while ((got = reader.readAudio(chunk.data(), 4096)) > 0) all.insert(all.end(), chunk.begin(), chunk.begin() + (std::ptrdiff_t) (got * 2));
  const size_t frames48 = all.size() / 2;
  std::vector<float> left;
  double sumSquares = 0.0;
  for (size_t i = frames48 / 4; i < frames48 * 3 / 4; ++i) {
    left.push_back(all[i * 2]);
    sumSquares += (double) all[i * 2] * all[i * 2];
  }
  const double rms = left.empty() ? 0.0 : std::sqrt(sumSquares / (double) left.size());
  const double pitch = pitchOf(left, kAudioRate);
  std::printf("       %zu frames at 48 kHz, %.1f Hz, rms %.3f\n", frames48, pitch, rms);
  check(frames48 > 46000 && frames48 < 50500, "about one second of it");
  check(std::fabs(pitch - 440.0) < 3.0, "at 440 Hz");
  check(std::fabs(rms - 0.3536) < 0.04, "at half scale (rms 0.354)");

  const bool resampled = reader.setAudioFormat(44100, 1);
  std::printf("       44.1 kHz mono: %s (%d Hz, %d ch)\n", resampled ? "accepted" : reader.lastError().c_str(),
              reader.audioSampleRate(), reader.audioChannels());
  check(resampled && reader.audioSampleRate() == 44100 && reader.audioChannels() == 1,
        "it is resampled and downmixed to 44.1 kHz mono on request");
  if (resampled) {
    reader.seekAudio(0.5);
    std::vector<float> rest;
    while ((got = reader.readAudio(chunk.data(), 4096)) > 0) rest.insert(rest.end(), chunk.begin(), chunk.begin() + (std::ptrdiff_t) got);
    const double restPitch = pitchOf(std::vector<float>(rest.begin() + (std::ptrdiff_t) (rest.size() / 4), rest.begin() + (std::ptrdiff_t) (rest.size() * 3 / 4)), 44100);
    std::printf("       after seekAudio(0.5): %zu frames, %.1f Hz\n", rest.size(), restPitch);
    check(rest.size() > 20000 && rest.size() < 24500, "seekAudio(0.5) leaves half a second");
    check(std::fabs(restPitch - 440.0) < 3.0, "still at 440 Hz after resampling");

    // Closed and opened again: no soundtrack format until one is set up,
    // and the sound from the top. close() kept the last file's format and
    // where its sound had been sought to, so the next file read from 0.5 s.
    reader.close();
    char said[160];
    std::snprintf(said, sizeof(said), "closed, it delivers no soundtrack format (%d Hz, %d ch)",
                  reader.audioSampleRate(), reader.audioChannels());
    check(reader.audioSampleRate() == 0 && reader.audioChannels() == 0, said);
    if (reader.open(file, &error)) {
      const int rateBefore = reader.audioSampleRate();
      std::vector<float> again;
      while ((got = reader.readAudio(chunk.data(), 4096)) > 0) again.insert(again.end(), chunk.begin(), chunk.begin() + (std::ptrdiff_t) got);
      std::snprintf(said, sizeof(said),
                    "reopened, none until it is read (%d Hz), then all of it from the top at 44.1 kHz mono (%zu frames)",
                    rateBefore, again.size());
      check(rateBefore == 0 && reader.audioSampleRate() == 44100 && again.size() > 42000 && again.size() < 46500, said);
    }
  }

  VideoReader missing;
  check(!missing.open(file + ".does-not-exist", &error) && !error.empty(), "a missing file is refused with a reason");
  std::printf("       (%s)\n", error.c_str());
  const std::string text = tempPath("not-a-video.mp4");
  if (std::FILE* f = pathio::open(text.c_str(), "wb")) {
    std::fputs("this is plainly not a video file\n", f);
    std::fclose(f);
  }
  check(!missing.open(text, &error), "so is a text file wearing a .mp4 name");
  pathio::remove(text.c_str());
}

void paintInto(VideoComponent& v, Bitmap& b) {
  b.clear(Colour(255, 0, 255));
  Graphics g(b);
  v.paint(g);
}

/** An intro that goes away at its end: its own handler deletes the player,
 *  which went on to read the next handler out of it. */
void testVideoDeletedAtItsEnd(const std::string& file) {
  VideoComponent* v = new VideoComponent();
  VideoComponent* gone = v;
  v->onPlaybackEnded = [&v] {
    VideoComponent* p = v;
    v = nullptr;
    delete p;
  };
  if (v->load(file)) {
    v->setPlaySpeed(16.0);
    v->play();
    const auto t0 = std::chrono::steady_clock::now();
    while (v && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
      gone->update();
      idle(2);
    }
  }
  check(v == nullptr, "a player deleted by its onPlaybackEnded, and not touched after");
  delete v;
}

void testVideoComponent(const std::string& file) {
  std::printf("\nVideoComponent, playing the generated file\n");
  VideoComponent v;
  v.setBounds({0.0f, 0.0f, 400.0f, 200.0f});
  int started = 0, stopped = 0, ended = 0, errors = 0;
  std::string lastError;
  v.onPlaybackStarted = [&]() { ++started; };
  v.onPlaybackStopped = [&]() { ++stopped; };
  v.onPlaybackEnded = [&]() { ++ended; };
  v.onErrorOccurred = [&](const std::string& e) {
    ++errors;
    lastError = e;
  };

  std::string error;
  check(!v.load(file + ".missing", &error) && errors == 1 && !error.empty(),
        "loading a missing file fails, through onErrorOccurred too");
  check(v.load(file, &error), "the file loads");
  if (!v.isVideoOpen()) {
    std::printf("       %s\n", error.c_str());
    return;
  }
  check(v.videoWidth() == kVideoW && v.videoHeight() == kVideoH && std::fabs(v.videoDuration() - 1.0) < 0.1,
        "reporting its size and duration");
  check(!v.currentFrame().isEmpty() && middleHue(v.currentFrame()) == Hue::Red,
        "paused on its first frame, already decoded: a poster, not a black box");
  check(!v.isPlaying() && v.playPosition() == 0.0, "not playing, at 0");

  Bitmap canvas(400, 200);
  paintInto(v, canvas);
  // 4:3 in a 400x200 box: 266.7 wide, centred, black bars either side.
  const PremulColour bar = canvas.pixelAt(20, 100), picture = canvas.pixelAt(200, 100);
  check(bar.r == 0 && bar.g == 0 && bar.b == 0, "painted letterboxed: the bars are the background");
  check(hueOf(picture) == Hue::Red, "and the picture is the frame");
  // The picture spans x 66.7 to 333.3; its top quarter is white on the left
  // half (to x = 200) and black on the right.
  const PremulColour white = canvas.pixelAt(130, 10), black = canvas.pixelAt(270, 10);
  check(white.r > 200 && white.g > 200 && white.b > 200 && black.r < 50 && black.g < 50 && black.b < 50,
        "scaled, with its corner pattern where it belongs");

  v.setPlaySpeed(4.0);
  check(v.playSpeed() == 4.0, "speed 4x");
  v.play();
  check(v.isPlaying() && started == 1, "play() starts it and says so");
  std::vector<Hue> seen;
  const auto t0 = std::chrono::steady_clock::now();
  while (ended == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) {
    if (v.update()) {
      const Hue h = middleHue(v.currentFrame());
      if (seen.empty() || seen.back() != h) seen.push_back(h);
    }
    idle(2);
  }
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::string sequence;
  for (Hue h : seen) sequence += std::string(hueName(h)) + " ";
  std::printf("       %.3f s of wall time; colours shown: %s\n", elapsed, sequence.c_str());
  check(ended == 1 && stopped == 1, "it reaches the end: onPlaybackEnded, and onPlaybackStopped");
  check(elapsed > 0.2 && elapsed < 0.9, "one second of video in about a quarter of a second, at 4x (well under the 1 s of 1x)");
#if defined(__APPLE__)
  // Key frames alone at this speed, and this file has one.
  for (int i = 0; i < 1000 && middleHue(v.currentFrame()) != Hue::Blue; ++i) {
    v.update();
    idle(2);
  }
  check(ended == 1 && middleHue(v.currentFrame()) == Hue::Blue, "leaving its last frame on screen");
#else
  check(seen.size() >= 2 && seen.back() == Hue::Blue && (seen.front() == Hue::Red || seen.front() == Hue::Green),
        "showing red (or green), then on to blue, in order");
#endif
  check(!v.isPlaying() && std::fabs(v.playPosition() - v.videoDuration()) < 0.05, "and stops at the end");
  const VideoComponent::Stats s = v.stats();
  std::printf("       decoded %llu, shown %llu, dropped %llu\n", (unsigned long long) s.framesDecoded,
              (unsigned long long) s.framesShown, (unsigned long long) s.framesDropped);
#if defined(__APPLE__)
  (void) s;
#else
  check(s.framesDecoded >= (uint64_t) kFrames && s.framesShown > 10, "every frame decoded, and most shown");
#endif

  // Paused seeks deliver the frame there.
  // The frame of an earlier seek may still come first; the one there is what
  // stays.
  const auto settlesAt = [&](double seconds, Hue want) {
    v.setPlayPosition(seconds);
    const auto from = std::chrono::steady_clock::now();
    const auto since = [&] {
      return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
    };
    int frames = 0;
    // Long enough for a simulator on a busy machine; it ends at the frame.
    while (since() < 8.0) {
      if (v.update()) ++frames;
      if (frames > 0 && middleHue(v.currentFrame()) == want) break;
      idle(2);
    }
    const double took = since();
    for (int i = 0; i < 50; ++i) {
      v.update();
      idle(2);
    }
    const Hue h = middleHue(v.currentFrame());
    std::printf("       %s at %.6f s after %.3f s, %d frame(s)\n", hueName(h), v.playPosition(), took, frames);
    return frames > 0 && h == want && std::fabs(v.playPosition() - seconds) < 1e-9;
  };
  check(settlesAt(0.5, Hue::Green),
        "a paused seek to 0.5 s shows frame 15 (green), and the position is exactly 0.5");
  // Scrubbing: a seek whose frame nothing took, then another.
  check(settlesAt(0.9, Hue::Blue), "...one to 0.9 s frame 27 (blue)");
  v.setPlayPosition(0.1);
  idle(100);
  check(settlesAt(0.5, Hue::Green), "...and after two in a row, the second one's frame stays");
#if defined(_WIN32)
  // No frame begins there, and the picture stayed as it was.
  check(settlesAt(v.videoDuration(), Hue::Blue), "...and one to the very end shows the last frame");
  check(settlesAt(0.5, Hue::Green), "...and back again");
#endif

  v.play();
#if defined(__APPLE__)
  for (int i = 0; i < 1000 && v.playPosition() <= 0.5; ++i) idle(1); // it takes a while to start
#else
  idle(50);
#endif
  const double during = v.playPosition();
  v.pause();
  const double paused = v.playPosition();
  idle(50);
  check(during > 0.5 && paused >= during && std::fabs(v.playPosition() - paused) < 1e-9,
        "the clock runs while playing and holds still when paused");
  check(stopped == 2, "pause() reports a stop");
  v.stop();
  check(v.playPosition() == 0.0 && !v.isPlaying(), "stop() goes back to the start");

  v.setPlaySpeed(100.0);
  check(v.playSpeed() == 16.0, "speed is clamped to 16x");
  v.setPlaySpeed(std::nan(""));
  check(v.playSpeed() == 1.0, "and a NaN speed is 1x");
  v.setAudioVolume(3.0f);
  check(v.audioVolume() == 1.0f, "volume is clamped to 1");
  v.setAudioVolume(0.25f);
  check(v.audioVolume() == 0.25f && !v.isAudioEnabled(), "the soundtrack is OFF until asked for");

  // The soundtrack through the SDK's own WASAPI output, if this machine has
  // a device; there is nothing to listen with, so what is checked is that it
  // was decoded and queued -- or that the reason it could not be is given.
  // Enabled while PAUSED: the device opens now (slowly, the first time a
  // process does it) and stays open, so play and seek do not pay for it.
  v.setPlaySpeed(1.0);
#if defined(__APPLE__)
  // AVPlayer has the sound, and says nothing of it. Silent: it is somebody's
  // machine.
  v.setAudioVolume(0.0f);
  v.setAudioEnabled(true);
  for (int i = 0; i < 1000 && middleHue(v.currentFrame()) != Hue::Red; ++i) { // what stop() went back to
    v.update();
    idle(2);
  }
  check(middleHue(v.currentFrame()) == Hue::Red, "and shows the first frame again");
  v.play();
  const uint64_t shownBefore = v.stats().framesShown;
  std::vector<Hue> all;
  for (int i = 0; i < 5000 && v.isPlaying(); ++i) {
    if (v.update() && (all.empty() || all.back() != middleHue(v.currentFrame()))) all.push_back(middleHue(v.currentFrame()));
    idle(1);
  }
  std::printf("       %llu frames at 1x:", (unsigned long long) (v.stats().framesShown - shownBefore));
  for (const Hue h : all) std::printf(" %s", hueName(h));
  std::printf("\n");
  check(all == std::vector<Hue>{Hue::Red, Hue::Green, Hue::Blue} && v.stats().framesShown > shownBefore + 10,
        "at 1x with its soundtrack on it shows red, green and blue, in order");
  check(ended == 2, "...and ends once more");
#else
  v.setAudioEnabled(true);
  auto waitFor = [&](auto done, int ms) {
    const auto t = std::chrono::steady_clock::now();
    while (!done() && std::chrono::steady_clock::now() - t < std::chrono::milliseconds(ms)) {
      v.update();
      idle(1);
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
  };
  // Ten seconds: opening a device is slow the first time a process does it,
  // slower on a machine busy compiling, and this checks that it opens.
  const double openMs = waitFor([&]() { return v.stats().audioDeviceOpen || !v.stats().audioError.empty(); }, 10000);
  VideoComponent::Stats as = v.stats();
  if (!as.audioError.empty()) {
    std::printf("       soundtrack: no output here (%s)\n", as.audioError.c_str());
    check(true, "enabled, the soundtrack reports why it cannot play (no output device)");
  } else {
    std::printf("       the output device opened in %.0f ms, while paused\n", openMs);
    check(as.audioDeviceOpen && as.audioFramesQueued == 0, "enabling it while paused opens the device and queues nothing");
    const uint64_t before = as.audioFramesQueued;
    v.play();
    // What play() promises is that the device is already open and sound
    // follows, not a time: a run beside two full builds took over 300 ms to
    // queue half a second, on the same open device. The time is printed.
    const double playMs = waitFor([&]() { return v.stats().audioFramesQueued > before + 10000; }, 5000);
    std::printf("       play: %.1f ms to the first half second of sound queued\n", playMs);
    check(v.stats().audioFramesQueued > before + 10000 && v.stats().audioDeviceOpen,
          "play() starts the sound on the device it already opened -- no device to open");
    const double positionAfterStart = v.playPosition();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(v.playPosition() > positionAfterStart + 0.05, "and the picture's clock runs on with it");
    const uint64_t beforeSeek = v.stats().audioFramesQueued;
    v.setPlayPosition(0.1);
    // What a seek promises is a refill on the device already open -- under a
    // second even beside a full build, where reopening the device took
    // several. The time is printed.
    const double seekMs = waitFor([&]() { return v.stats().audioFramesQueued > beforeSeek + 10000; }, 5000);
    std::printf("       seek while playing: %.1f ms to refill from the new position\n", seekMs);
    check(v.stats().audioFramesQueued > beforeSeek + 10000 && seekMs < 1000,
          "a seek while playing refills the soundtrack from the new position");
    v.pause();
    v.setAudioEnabled(false);
    waitFor([&]() { return !v.stats().audioDeviceOpen; }, 5000);
    check(!v.stats().audioDeviceOpen, "disabling the soundtrack closes the device");
  }
#endif

  v.closeVideo();
  check(!v.isVideoOpen() && v.currentFrame().isEmpty() && v.playPosition() == 0.0, "closeVideo() lets it all go");
}

#if defined(__APPLE__)
/** What AVFoundation answers in its own way. */
void testVideoOnMac(const std::string& file) {
  std::printf("\nVideo, as macOS has it\n");
  std::string error;
  VideoReader reader;
  check(reader.open(file, &error), "the file, for formats nobody has");
  for (const int rate : {3, 1000000, 2000000000}) {
    const bool taken = reader.setAudioFormat(rate, 2);
    std::vector<float> sound(256);
    const size_t got = reader.readAudio(sound.data(), 128);
    std::printf("       %d Hz: %s, %zu frames\n", rate, taken ? "taken" : reader.lastError().c_str(), got);
    check(taken || (!reader.lastError().empty() && got == 0 && reader.audioSampleRate() == 0),
          "a sample rate it cannot do is refused with a reason");
  }
  check(reader.setAudioFormat(48000, 2), "...and one it can is taken after that");

  const std::string wide = tempPath("wide.mp4");
  check(video_fixture::write(wide, error, 2), "a file with pixels twice as wide as high");
  Bitmap frame;
  check(reader.open(wide, &error) && reader.readFrame(frame), "it opens");
  std::printf("       says %dx%d, gives %dx%d\n", reader.width(), reader.height(), frame.width(), frame.height());
  check(reader.width() == kVideoW && reader.height() == kVideoH && frame.width() == kVideoW && frame.height() == kVideoH,
        "the size it says is the size of its frames");
  VideoComponent v;
  check(v.load(wide, &error) && v.videoWidth() == kVideoW && v.videoHeight() == kVideoH, "...in a player too");
  v.closeVideo();
  reader.close();
  pathio::remove(wide.c_str());

  // The index is at the end of the file or the front, the pictures between:
  // spoiled there, it opens, and fails part of the way.
  const std::string broken = tempPath("broken.mp4");
  std::vector<uint8_t> bytes;
  if (std::FILE* f = pathio::open(file.c_str(), "rb")) {
    int c;
    while ((c = std::fgetc(f)) != EOF) bytes.push_back((uint8_t) c);
    std::fclose(f);
  }
  size_t mdat = 0;
  for (size_t i = 0; i + 4 < bytes.size() && !mdat; ++i)
    if (std::memcmp(&bytes[i], "mdat", 4) == 0) mdat = i + 4;
  size_t size = 0; // 32 bits before the name, or 1 there and 64 after it
  if (mdat >= 8) {
    for (size_t i = mdat - 8; i < mdat - 4; ++i) size = size << 8 | bytes[i];
    if (size == 1)
      for (size_t i = mdat; i < mdat + 8; ++i) size = size << 8 | bytes[i];
    size &= 0xffffff;
    for (size_t i = mdat + size / 4; i < mdat + size * 3 / 4 && i < bytes.size(); ++i) bytes[i] = 0xff;
  }
  std::printf("       %zu bytes of samples in %zu, the middle half spoiled\n", size, bytes.size());
  if (std::FILE* f = pathio::open(broken.c_str(), "wb")) {
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
  }
  int frames = 0;
  if (reader.open(broken, &error))
    while (reader.readFrame(frame)) ++frames;
  std::printf("       %d frames, then: %s\n", frames, reader.lastError().empty() ? "nothing said" : reader.lastError().c_str());
  check(frames == kFrames || !reader.lastError().empty(), "a file spoiled in the middle does not end as if it were whole");
  reader.close();

  std::string said;
  int ended = 0;
  v.onErrorOccurred = [&](const std::string& e) { said = e; };
  v.onPlaybackEnded = [&] { ++ended; };
  if (v.load(broken)) {
    v.play();
    for (int i = 0; i < 3000 && said.empty() && !ended; ++i) {
      v.update();
      idle(2);
    }
  }
  std::printf("       the player: %s\n", said.empty() ? (ended ? "played to the end" : "nothing said") : said.c_str());
  // AVPlayer skips what it cannot decode, where the reader stops.
  check((!said.empty() || ended) && !v.isPlaying(), "...and a player comes to an end of it, one way or the other");
  v.closeVideo();
  pathio::remove(broken.c_str());
}
#endif

#endif // _WIN32 or __APPLE__

#if defined(_WIN32)
std::vector<uint8_t> fromHex(const char* p) {
  std::vector<uint8_t> out;
  for (; *p; p += 2) {
    const char byte[3] = {p[0], p[1], 0};
    out.push_back((uint8_t) std::strtoul(byte, nullptr, 16));
  }
  return out;
}

/** Where `what` is in `bytes`, from `from` on. */
size_t findIn(const std::vector<uint8_t>& bytes, const std::string& what, size_t from = 0) {
  return (size_t) (std::search(bytes.begin() + (std::ptrdiff_t) from, bytes.end(), what.begin(), what.end(),
                               [](uint8_t a, char b) { return a == (uint8_t) b; }) -
                   bytes.begin());
}

/** A small film on disk for as long as it is wanted. */
struct SmallFilm {
  std::string path;
  VideoReader reader;
  bool opened = false;
  SmallFilm(const char* leaf, const std::vector<uint8_t>& bytes) : path(tempPath(leaf)) {
    pathio::writeWhole(path.c_str(), bytes.data(), bytes.size());
    std::string why;
    opened = reader.open(path, &why);
    if (!opened) std::printf("  SKIPPED %s: %s\n", leaf, why.c_str());
  }
  ~SmallFilm() {
    reader.close();
    pathio::remove(path.c_str());
  }
  /** The soundtrack from `from` on, or nothing where this Windows has no
   *  decoder for it. */
  std::vector<float> sound(int rate, int channels, double from = 0.0) {
    std::vector<float> all, chunk(777 * (size_t) channels);
    if (!reader.hasAudio() || !reader.setAudioFormat(rate, channels)) return all;
    reader.seekAudio(from);
    size_t got = 0;
    while ((got = reader.readAudio(chunk.data(), 777)) > 0)
      all.insert(all.end(), chunk.begin(), chunk.begin() + (std::ptrdiff_t) (got * (size_t) channels));
    return all;
  }
};

/** The time of each frame, and in `white` that of the white one. */
std::vector<double> frameTimes(VideoReader& reader, double* white) {
  std::vector<double> times;
  Bitmap frame;
  double t = 0.0;
  *white = -1.0;
  while (reader.readFrame(frame, &t)) {
    times.push_back(t);
    if (*white < 0.0 && frame.pixelAt(frame.width() / 2, frame.height() / 2).g > 200) *white = t;
  }
  return times;
}

/** Whether a seek to each of these times gives the frame of that time. */
bool seeksToEach(VideoReader& reader, const std::vector<double>& times) {
  Bitmap frame;
  double t = -1.0;
  for (const double to : times)
    if (!reader.seek(to) || !reader.readFrame(frame, &t) || std::fabs(t - to) > 1e-6) return false;
  return !times.empty();
}

/** The times Media Foundation itself gives in a file, of packets as they are and
 *  decoded, from the start and after a seek to 0.2 s. No check: versions of
 *  Windows differ in them, and this is what tells how. */
void printTimesGiven(const std::string& path) {
  for (const bool picture : {true, false})
    for (const bool decoded : {false, true}) {
      detail::mf::Ref<IMFSourceReader> reader;
      detail::mf::Ref<IMFAttributes> attributes;
      const DWORD track = picture ? (DWORD) MF_SOURCE_READER_FIRST_VIDEO_STREAM : (DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM;
      if (FAILED(MFCreateAttributes(attributes.put(), 1))) return;
      attributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
      if (FAILED(MFCreateSourceReaderFromURL(pathio::widen(path.c_str()).c_str(), attributes.get(), reader.put()))) return;
      reader->SetStreamSelection((DWORD) MF_SOURCE_READER_ALL_STREAMS, FALSE);
      if (FAILED(reader->SetStreamSelection(track, TRUE))) continue;
      detail::mf::Ref<IMFMediaType> wanted;
      if (decoded && SUCCEEDED(MFCreateMediaType(wanted.put()))) {
        wanted->SetGUID(MF_MT_MAJOR_TYPE, picture ? MFMediaType_Video : MFMediaType_Audio);
        wanted->SetGUID(MF_MT_SUBTYPE, picture ? MFVideoFormat_RGB32 : MFAudioFormat_Float);
        if (FAILED(reader->SetCurrentMediaType(track, nullptr, wanted.get()))) continue;
      }
      std::printf("       Windows gives the %s%s", picture ? "picture" : "sound", decoded ? ", decoded:" : ":");
      for (const bool sought : {false, true}) {
        PROPVARIANT to;
        PropVariantInit(&to);
        to.vt = VT_I8;
        to.hVal.QuadPart = 2000000;
        if (sought) std::printf(", from 0.2 s");
        if (sought && FAILED(reader->SetCurrentPosition(GUID_NULL, to))) std::printf(" refused");
        for (int i = 0, got = 0; i < 100 && got < 6; ++i) {
          DWORD stream = 0, flags = 0;
          LONGLONG time = 0;
          detail::mf::Ref<IMFSample> sample;
          if (FAILED(reader->ReadSample(track, 0, &stream, &flags, &time, sample.put())) ||
              (flags & MF_SOURCE_READERF_ENDOFSTREAM))
            break;
          if (!sample) continue;
          std::printf(" %.4f", (double) time / 1e7);
          ++got;
        }
      }
      std::printf("\n");
    }
}

void testVideoFromElsewhere() {
  std::printf("\nVideoReader, on files Windows does not write itself\n");
  // Asked of the kernel: GetVersionEx says 6.2 to a program without a manifest.
  struct { // RTL_OSVERSIONINFOW
    ULONG size = 0, major = 0, minor = 0, build = 0, platform = 0;
    WCHAR pack[128] = {};
  } version;
  version.size = sizeof(version);
  using GetVersion = LONG(WINAPI*)(void*);
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const GetVersion getVersion =
      ntdll ? reinterpret_cast<GetVersion>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))) : nullptr;
  if (getVersion) getVersion(&version);
  std::printf("       Windows %lu.%lu.%lu\n", version.major, version.minor, version.build);
  char said[240];

  // An encoder that reorders its pictures has the first one 0.08 s into the
  // track, and the edit list says so. Media Foundation passes that over: the
  // picture ran two frames late, and a seek gave the frame two before.
  struct Edits {
    const char* what;
    double wait;      // of both tracks, in seconds
    uint32_t picture, sound; // where each begins, in its track's units
    size_t frames;
    double event; // when the white picture and the click are due
    size_t before; // pictures from before the beginning, which Windows 11 gives as well where a wait is
  };
  const Edits edits[] = {{"as the encoder left it", 0.0, 1024, 1024, 12, 0.2, 0},
                         {"cut at 0.12 s without encoding it again", 0.0, 1024 + 1536, 1024 + 5760, 9, 0.08, 0},
                         {"coming in 0.2 s late", 0.2, 1024, 1024, 12, 0.4, 0},
                         {"cut and coming in late", 0.2, 1024 + 1536, 1024 + 5760, 9, 0.28, 3}};
  for (const Edits& e : edits) {
    std::vector<uint8_t> bytes = fromHex(mp4files::kReorderedMp4);
    size_t at = 0;
    for (const uint32_t begin : {e.picture, e.sound}) {
      at = findIn(bytes, "elst", at) + 8;
      std::vector<uint32_t> list = {1, 480, begin, 0x10000};
      if (e.wait > 0.0) list = {2, (uint32_t) (e.wait * 1000.0 + 0.5), 0xffffffffu, 0x10000, 480, begin, 0x10000};
      for (size_t i = 0; i < list.size() * 4; ++i) bytes[at + i] = (uint8_t) (list[i / 4] >> (24 - 8 * (i % 4)));
    }
    SmallFilm film("edits.mp4", bytes);
    std::printf("       a film %s: %.3f s\n", e.what, film.reader.duration());
    printTimesGiven(film.path);
    if (!film.opened) return;
    double white = 0.0;
    const std::vector<double> times = frameTimes(film.reader, &white);
    const double first = times.empty() ? -1.0 : times.front();
    std::snprintf(said, sizeof(said), "a film %s: %zu frames of %zu from %.3f s, the white one at %.3f of %.3f", e.what,
                  times.size(), e.frames, first, white, e.event);
    check((times.size() == e.frames || times.size() == e.frames + e.before) && std::fabs(first - e.wait) < 1e-6 && std::fabs(white - e.event) < 1e-6, said);
    check(seeksToEach(film.reader, times), "...and a seek to each frame gives that frame");
    // The last is 0.01 s into the sound: of a track that comes in late, the
    // packet there has the time 0, as the one before it has.
    for (const double from : {0.0, 0.05, e.wait + 0.01}) {
      const std::vector<float> heard = film.sound(48000, 1, from);
      if (heard.empty()) {
        std::printf("  SKIPPED its sound: %s\n", film.reader.lastError().c_str());
        break;
      }
      size_t peak = 0;
      for (size_t i = 0; i < heard.size(); ++i)
        if (std::fabs(heard[i]) > std::fabs(heard[peak])) peak = i;
      const double click = from + (double) peak / 48000.0;
      std::snprintf(said, sizeof(said), "...and the click with it, read from %.2f s: %.4f", from, click);
      check(std::fabs(click - e.event) < 0.001, said);
    }
    // Through a resampler, which holds back the first of it: that was taken
    // off twice, of a track whose times have its run-up off already.
    const std::vector<float> all = film.sound(44100, 1), later = film.sound(44100, 1, 0.3);
    if (all.empty()) continue;
    std::snprintf(said, sizeof(said), "...and at another rate, %zu samples and %zu from 0.3 s on", all.size(), later.size());
    check(std::abs((long) all.size() - 13230 - (long) later.size()) <= 8, said);
  }

  // In fragments there are no tables to hold its times against. No check of it: on
  // Server 2022 it was not seen what it does with these.
  {
    SmallFilm film("fragments.mp4", fromHex(mp4files::kReorderedFragments));
    printTimesGiven(film.path);
    if (!film.opened) return;
    double white = 0.0;
    const std::vector<double> times = frameTimes(film.reader, &white);
    std::printf("       a film in fragments: %zu frames of 12 from %.3f of 0.000 s, the white one at %.3f of 0.200\n",
                times.size(), times.empty() ? -1.0 : times.front(), white);
  }

  // Of AAC at 24 kHz the decoder first says 48 kHz stereo. Asked for just that,
  // it gave what it had, unconverted: twice as fast, or in mono four times.
  for (const bool stereo : {false, true}) {
    SmallFilm film("lowrate.mp4", fromHex(stereo ? mp4files::kLowRateStereo : mp4files::kLowRateMono));
    if (!film.opened) return;
    for (const double from : {0.0, 0.25}) {
      const std::vector<float> heard = film.sound(48000, 2, from);
      if (heard.empty()) {
        std::printf("  SKIPPED 24 kHz AAC: %s\n", film.reader.lastError().c_str());
        break;
      }
      std::vector<float> left;
      for (size_t i = heard.size() / 8 * 2; i < heard.size() / 8 * 6; i += 2) left.push_back(heard[i]);
      const double seconds = (double) (heard.size() / 2) / 48000.0, pitch = pitchOf(left, 48000);
      std::snprintf(said, sizeof(said), "500 Hz in 24 kHz %s AAC, at 48 kHz stereo from %.2f s: %.3f s at %.1f Hz",
                    stereo ? "stereo" : "mono", from, seconds, pitch);
      check(std::fabs(seconds - (0.5 - from)) < 0.02 && std::fabs(pitch - 500.0) < 5.0, said);
    }
  }

  // Media Foundation halves the rate of a Matroska file that says it is
  // progressive, and makes one up where it gives none. Half a frame of half the
  // rate is a whole one, and a seek gave the frame before.
  const char* const says[] = {"says it is progressive", "says nothing of that", "gives no rate"};
  for (int kind = 0; kind < 3; ++kind) {
    std::vector<uint8_t> bytes = fromHex(mp4files::kReorderedMkv);
    if (kind == 1) bytes[findIn(bytes, "\x9A\x81\x02")] = 0xEC; // an element of nothing, as long
    if (kind == 2) {
      const size_t at = findIn(bytes, "\x23\xE3\x83\x84");
      bytes[at] = 0xEC;
      bytes[at + 1] = 0x86;
    }
    SmallFilm film("rate.mkv", bytes);
    if (!film.opened) return;
    double white = 0.0;
    const std::vector<double> times = frameTimes(film.reader, &white);
    std::snprintf(said, sizeof(said), "a Matroska file that %s: %.3f frames a second, %zu frames, the white one at %.3f",
                  says[kind], film.reader.frameRate(), times.size(), white);
    check(std::fabs(film.reader.frameRate() - 25.0) < 0.01 && times.size() == 12 && std::fabs(white - 0.2) < 1e-6, said);
    check(seeksToEach(film.reader, times), "...and a seek to each frame gives that frame");
  }

  // Apple Lossless comes with the centre first and the LFE last, and was folded
  // as if in a WAV's order. 0.125 in the left, 0.25 in the right, and so on.
  for (const bool mkv : {false, true}) {
    SmallFilm film(mkv ? "surround.mkv" : "surround.mov", fromHex(mkv ? mp4files::kAlac51Mkv : mp4files::kAlac51Mov));
    if (!film.opened) return;
    const std::vector<float> two = film.sound(48000, 2), one = film.sound(48000, 1), six = film.sound(48000, 6);
    if (two.empty()) {
      std::printf("  SKIPPED Apple Lossless: %s\n", film.reader.lastError().c_str());
      break;
    }
    bool placed = six.size() == 4800 * 6 && one.size() == 4800 && two.size() == 4800 * 2;
    for (size_t i = 0; placed && i < six.size(); ++i) placed = std::fabs(six[i] - 0.125f * (float) (i % 6 + 1)) < 1e-3f;
    const float l = placed ? two[4800] : 0.0f, r = placed ? two[4801] : 0.0f, m = placed ? one[2400] : 0.0f;
    std::snprintf(said, sizeof(said), "5.1 in Apple Lossless in %s: each of six in its place, and folded %.4f %.4f, %.4f",
                  mkv ? "Matroska" : "QuickTime", l, r, m);
    // Each channel's share, as Windows itself folds a PCM soundtrack of six.
    check(placed && std::fabs(l - 0.4287f) < 0.002f && std::fabs(r - 0.4808f) < 0.002f && std::fabs(m - 0.4279f) < 0.002f,
          said);
    check(!film.reader.setAudioFormat(48000, 4) && !film.reader.lastError().empty(), "...and to four, which it is not, refused");
    check(film.sound(48000, 2, 0.05).size() == 2400 * 2, "...and heard again from the middle");
  }

  // Vorbis comes in a WAV's order, and Windows' decoder says of six channels
  // that they are others: the left was in both sides, and the right hardly heard.
  {
    SmallFilm film("surround.webm", fromHex(mp4files::kVorbis51Webm));
    if (!film.opened) return;
    const double tones[6] = {500.0, 1000.0, 1500.0, 60.0, 2500.0, 3000.0};
    // How much of channel `in`, by its tone, is in channel `out` of `channels`.
    const auto level = [&tones](const std::vector<float>& heard, size_t channels, size_t out, size_t in) {
      double s = 0.0, c = 0.0;
      for (size_t i = 4800; i < 9600; ++i) {
        const double at = 2.0 * 3.14159265358979323846 * tones[in] * (double) i / 48000.0;
        s += heard[i * channels + out] * std::sin(at);
        c += heard[i * channels + out] * std::cos(at);
      }
      return 2.0 * std::sqrt(s * s + c * c) / 4800.0 / 0.125;
    };
    const std::vector<float> two = film.sound(48000, 2), one = film.sound(48000, 1), six = film.sound(48000, 6);
    if (two.empty()) {
      std::printf("  SKIPPED Vorbis: %s\n", film.reader.lastError().c_str());
      return;
    }
    const bool whole = two.size() >= 9600 * 2 && one.size() >= 9600 && six.size() >= 9600 * 6;
    // Each channel's share, as Windows itself folds a PCM soundtrack of six.
    const double left[6] = {0.314, 0.0, 0.222, 0.031, 0.268, 0.164}, right[6] = {0.0, 0.314, 0.222, 0.031, 0.164, 0.268};
    bool folded = whole, mono = whole, placed = whole;
    for (size_t in = 0; whole && in < 6; ++in) {
      const double l = level(two, 2, 0, in), r = level(two, 2, 1, in);
      std::printf("    %4.0f Hz: %.3f in the left, %.3f in the right\n", tones[in], l, r);
      folded = folded && std::fabs(l - left[in]) < 0.02 && std::fabs(r - right[in]) < 0.02;
      mono = mono && std::fabs(level(one, 1, 0, in) - (in == 3 ? 0.038 : 0.192)) < 0.02;
      for (size_t out = 0; out < 6; ++out) placed = placed && std::fabs(level(six, 6, out, in) - (in == out ? 1.0 : 0.0)) < 0.05;
    }
    check(folded, "5.1 in Vorbis, folded to two: each channel on its own side");
    check(mono && placed, "...and to one, and each of six in its place");
    check(!film.reader.setAudioFormat(48000, 4) && !film.reader.lastError().empty(), "...and to four, which it is not, refused");
  }
}

/** Seeking about in an HEVC film. The decoder of Windows, working on several
 *  pictures at once, had its threads wait for each other after some of the
 *  seeks -- in this film after 37 to 234 of them -- and readFrame() waited for
 *  them, for good. */
void testSeeksInHevc() {
  std::printf("\nVideoReader, seeking about in HEVC\n");
  SmallFilm film("seeks.mp4", fromHex(mp4files::kSmallHevc));
  if (!film.opened) return; // no decoder for it here
  double white = 0.0;
  const std::vector<double> times = frameTimes(film.reader, &white);
  check(times.size() == 24, "a small HEVC film has its 24 frames");
  constexpr int kSeeks = 600;
  std::atomic<int> done{0};
  int wrong = 0;
  std::thread worker([&] {
    detail::mf::ComScope com(COINIT_MULTITHREADED);
    VideoReader reader;
    if (!reader.open(film.path)) return;
    Bitmap frame;
    unsigned random = 12345;
    for (; done < kSeeks; ++done) {
      random = random * 1664525u + 1013904223u;
      const double to = 0.96 * ((random >> 8) % 1000) / 1000.0;
      double before = -1.0, t = 0.0;
      reader.seek(to);
      for (int i = 0; i < 3 && reader.readFrame(frame, &t); ++i, before = t)
        if (t <= before || (i == 0 && std::fabs(t - to) > 0.021)) ++wrong;
    }
  });
  // Still, for twenty seconds: it does not come back.
  for (int last = 0, still = 0; done < kSeeks && still < 2000; last = done) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    still = done == last ? still + 1 : 0;
  }
  char said[160];
  std::snprintf(said, sizeof(said), "...and each of %d seeks comes back (%d did)", kSeeks, done.load());
  check(done == kSeeks, said);
  if (done < kSeeks) {
    std::printf("\nMODULES TESTS FAILED\n");
    TerminateProcess(GetCurrentProcess(), 1); // Media Foundation does not end with that thread in it
  }
  worker.join();
  std::snprintf(said, sizeof(said), "...with the frame of its time, and the next ones in order (%d wrong)", wrong);
  check(wrong == 0, said);
}
#endif

void testVideo() {
  std::printf("\nVideo\n");
#if defined(__APPLE__)
  check(VideoReader::isAvailable() && VideoComponent::isAvailable(), "video is available on macOS");
  const std::string file = tempPath("synthetic.mp4");
  std::string why;
  const bool written = video_fixture::write(file, why);
  check(written, "AVFoundation's encoder writes the test file (H.264 + AAC)");
  if (!written) {
    std::printf("       %s\n", why.c_str());
    return;
  }
  testVideoReader(file);
  testVideoComponent(file);
  testVideoDeletedAtItsEnd(file);
  testVideoOnMac(file);
  pathio::remove(file.c_str());
#elif defined(_WIN32)
  check(VideoReader::isAvailable() && VideoComponent::isAvailable(), "video is available on Windows");
  detail::mf::ComScope com(COINIT_APARTMENTTHREADED);
  detail::mf::Startup startup;
  const std::string file = tempPath("synthetic.mp4");
  std::string why;
  const bool written = startup.ok() && video_fixture::write(file, why);
  check(written, "Media Foundation's encoder writes the test file (H.264 + AAC)");
  if (!written) {
    std::printf("       %s\n", why.c_str());
    return;
  }
  testVideoReader(file);
  testVideoComponent(file);
  testVideoDeletedAtItsEnd(file);
  testVideoFromElsewhere();
  testSeeksInHevc();
  pathio::remove(file.c_str());
#else
  std::printf("  SKIPPED video decoding: there is none on this platform\n");
  check(!VideoComponent::isAvailable() || VideoReader::isAvailable(), "availability is consistent");
  VideoComponent v;
  std::string error;
  check(!v.load("anything.mp4", &error) && !error.empty(), "load() reports that video is not available here");
#endif
}

void testCamera() {
  std::printf("\nCameraDevice\n");
  const std::vector<std::string> names = CameraDevice::availableDevices();
  std::printf("       %zu camera(s)%s\n", names.size(), names.empty() ? " -- this machine has none" : "");
  for (const std::string& n : names) std::printf("         %s\n", n.c_str());
  std::string error;
  check(CameraDevice::openDevice((int) names.size(), 0, 0, 1920, 1080, &error) == nullptr && !error.empty(),
        "opening one past the last camera fails, with a reason");
  std::printf("       (%s)\n", error.c_str());
  error.clear();
  check(CameraDevice::openDevice(-1, 0, 0, 1920, 1080, &error) == nullptr && !error.empty(),
        "a negative index fails the same way");
  if (names.empty()) {
    std::printf("  NOTE no camera is attached: enumeration and the refusal paths are all that ran\n");
    return;
  }
  error.clear();
  std::unique_ptr<CameraDevice> camera = CameraDevice::openDevice(0, 0, 0, 1280, 720, &error);
  if (!camera) {
    std::printf("  NOTE camera 0 would not open (%s) -- in use, or refused by privacy settings\n", error.c_str());
    return;
  }
  struct Grab : CameraDevice::Listener {
    std::atomic<int> frames{0};
    std::atomic<int> width{0};
    void imageReceived(const Bitmap& image) override {
      width = image.width();
      ++frames;
    }
  } grab;
  camera->addListener(&grab);
  std::atomic<bool> still{false};
  camera->takeStillPicture([&](const Bitmap& image) { still = !image.isEmpty(); });
  const auto t0 = std::chrono::steady_clock::now();
  while ((grab.frames < 3 || !still) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  camera->removeListener(&grab);
  std::printf("       %s: %d frames at %dx%d\n", camera->name().c_str(), grab.frames.load(), camera->width(),
              camera->height());
  check(grab.frames >= 3 && grab.width > 0, "an attached camera delivers frames to a listener");
  check(still.load(), "and a still picture");
}

} // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  testAnalyticsCore();
  testThreadedBatching();
  testThreadedWaitsForASend();
  testThreadedRetry();
  testRateAndBound();
  testPersistence();
  testRealThread();
  testButtonTracker();
  testVideo();
  testCamera();
  std::printf("\n%s\n", failures ? "MODULES TESTS FAILED" : "MODULES TESTS PASSED");
  return failures ? 1 : 0;
}
