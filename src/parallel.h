//
//  parallel.h
//  Efficient Compression Tool
//

#ifndef ECT_PARALLEL_H_
#define ECT_PARALLEL_H_

#include <cstddef>

#ifndef NOMULTI
#include <atomic>
#include <thread>
#include <vector>
#endif

/* Calls job(0) to job(n - 1), in that order, on up to threads threads. */
template <class Job>
void RunJobs(size_t n, unsigned threads, const Job& job) {
#ifndef NOMULTI
  if (threads > 1 && n > 1) {
    std::atomic<size_t> next(0);
    auto worker = [&]() {
      for (size_t i; (i = next.fetch_add(1)) < n;) job(i);
    };
    std::vector<std::thread> pool;
    for (size_t t = 1; t < n && t < threads; t++) pool.emplace_back(worker);
    worker();
    for (std::thread& t : pool) t.join();
    return;
  }
#endif
  (void)threads;
  for (size_t i = 0; i < n; i++) job(i);
}

#endif /* ECT_PARALLEL_H_ */
