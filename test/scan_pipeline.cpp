// g++ -std=c++11 -Wall -Wextra -Werror test/scan_pipeline.cpp -o /tmp/scan-test && /tmp/scan-test
#include "../src/scan_pipeline.h"
#include "../src/queue_file.h"
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include <fstream>
#include <string>

static void testQueue()
{
  char dir[] = "/tmp/lopqr-XXXXXX";
  assert(mkdtemp(dir));
  const std::string file = std::string(dir) + "/queue.jsonl";
  const std::string temp = std::string(dir) + "/queue.tmp";
  uint32_t count = 9;
  assert(countQueue(file.c_str(), count) && count == 0);
  std::ofstream(file) << "first\nsecond\nthird\n";
  assert(countQueue(file.c_str(), count) && count == 3);
  assert(!countQueue(dir, count) && count == 3);
  assert(!countQueue((file + "/missing").c_str(), count) && count == 3);
  bool mask[] = {true, false};
  // Failed copy and stale temp both leave the old queue authoritative.
  assert(!compactQueue(file.c_str(), (file + "/missing").c_str(), mask, 2, count));
  assert(count == 3);
  std::ofstream(temp) << "incomplete";
  assert(compactQueue(file.c_str(), temp.c_str(), mask, 2, count));
  assert(count == 2);
  std::ifstream rows(file);
  std::string row;
  assert(std::getline(rows, row) && row == "second");
  assert(std::getline(rows, row) && row == "third");
  rows.close();
  mask[1] = true;
  assert(compactQueue(file.c_str(), temp.c_str(), mask, 2, count));
  assert(count == 0 && std::ifstream(file).peek() == EOF);
  assert(remove(file.c_str()) == 0);
  assert(rmdir(dir) == 0);
}

int main()
{
  testQueue();
  assert(queueAllowsSetup(false, "host", "A", "other"));
  assert(queueAllowsSetup(true, "host", "A", "host"));
  assert(!queueAllowsSetup(true, "host", "A", "other"));
  assert(!queueAllowsSetup(true, "host", "", "host"));

  // Clock retry budgets follow event_id rather than batch slot position.
  ClockRetryTracker<8> retries;
  assert(retries.recordAttempt("ev-1"));
  assert(retries.recordAttempt("ev-1"));
  assert(!retries.recordAttempt("ev-1")); // exhausted after 2 retries
  const char *shiftedBatch[] = {"ev-2", "ev-1"};
  retries.retainOnly(shiftedBatch, 2);
  assert(retries.recordAttempt("ev-2"));  // unaffected by ev-1's attempts
  assert(!retries.recordAttempt("ev-1")); // still exhausted even after shifting slot
  const char *afterDrop[] = {"ev-2"};
  retries.retainOnly(afterDrop, 1);
  assert(retries.recordAttempt("ev-1"));  // pruned once no longer in batch
  retries.clear();
  assert(retries.recordAttempt("ev-2"));
  PresentationFilter f;
  assert(!f.accept("123456789012345678901234567890123", 0, 3000));
  assert(f.accept("DD", 0, 3000));
  f.finishFrame(0, 3000);
  f.finishFrame(1000, 3000);
  assert(f.accept("EE", 1000, 3000));
  assert(!f.accept("DD", 1001, 3000)); // free slots preserve DD's cooldown
  f = {};
  assert(f.accept("AA", 0, 3000));
  assert(!f.accept("AA", 0, 3000));
  f.finishFrame(0, 3000);
  for (uint32_t t = 100; t <= 601000; t += 100)
  {
    assert(!f.accept("AA", t, 3000)); // continuous presence past ten minutes
    f.finishFrame(t, 3000);
  }
  f.finishFrame(601500, 3000); // missed frames
  assert(!f.accept("AA", 601600, 3000));
  assert(f.accept("BB", 601600, 3000));
  f.finishFrame(601600, 3000);
  assert(!f.accept("BB", 602600, 3000));
  f.finishFrame(602600, 3000);
  assert(f.accept("AA", 603000, 3000));
  assert(!f.accept("BB", 605000, 3000)); // no observed absence for BB
  f.forget("AA"); // flash or enqueue failure
  assert(f.accept("AA", 605000, 3000));
  f.finishFrame(605000, 3000);
  f.finishFrame(606000, 3000);
  assert(!f.accept("AA", 607000, 3000)); // cooldown still active
  f.finishFrame(607000, 3000);
  f.finishFrame(608000, 3000);
  assert(f.accept("AA", 1005000, 3000)); // another class
  assert(f.accept("CC", UINT32_MAX - 500, 500));
  f.finishFrame(UINT32_MAX - 500, 500);
  f.finishFrame(500, 500);
  assert(f.accept("CC", 501, 500));
  assert(classifyScan(200, "recorded") == ScanAction::Complete);
  assert(classifyScan(200, "already_recorded") == ScanAction::Complete);
  assert(classifyScan(200, "") == ScanAction::Retry);
  assert(classifyScan(409, "no_active_session") == ScanAction::Reject);
  assert(classifyScan(422, "student_not_enrolled") == ScanAction::Reject);
  assert(classifyScan(409, "event_conflict") == ScanAction::Review);
  assert(classifyScan(422, "clock_ahead") == ScanAction::SyncClock);
  assert(classifyScan(422, "scan_expired") == ScanAction::Review);
  assert(classifyScan(500, "unknown") == ScanAction::Retry);
}
