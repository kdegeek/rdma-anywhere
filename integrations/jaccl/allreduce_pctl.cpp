// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
// allreduce_pctl.cpp - per-iteration latency distribution of JACCL all_sum.
//
// JACCL's allreduce_bench reports one mean per size. This program times every
// all_sum call separately and prints, per size, min / p50 / p90 / p99 /
// p99.9 / max / mean in microseconds (nearest-rank percentiles; with fewer
// than 1000 iterations p99.9 is the maximum).
//
// It uses JACCL's public API exactly as allreduce_bench does: the group comes
// from jaccl::init(strict = true), i.e. from JACCL_RANK, JACCL_IBV_DEVICES and
// JACCL_COORDINATOR. The all_sum is out of place. Before every iteration the
// input is refilled with a pattern that depends on the rank, the element index
// and the iteration, and after the timed call the whole output is checked
// (outside the timed region), so stale or misplaced data is detected. The
// error counts of all ranks are summed with all_sum at the end.
//
// Usage: jaccl_allreduce_pctl [-w warmup] [-n iters_small] [-N iters_large]
//                             [-t threshold] [-s sizes] [-d dtype] [-a]
//   -w  warm-up iterations per size                     (default 20)
//   -n  timed iterations for sizes <= threshold         (default 2000)
//   -N  timed iterations for sizes >  threshold         (default 200)
//   -t  threshold in bytes                              (default 32K)
//   -s  comma-separated sizes, suffixes K and M allowed
//       (default 1,8K,14K,16K,32K,512K,16M)
//   -d  float32 | float16 | bfloat16                    (default float32);
//       sizes that are not a multiple of the element size use uint8
//   -a  every rank prints its own table (default: rank 0 only)

#include <jaccl/jaccl.h>
#include <jaccl/types.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

size_t parse_size(const std::string& s) {
  char* end = nullptr;
  double v = std::strtod(s.c_str(), &end);
  if (end && (*end == 'K' || *end == 'k')) {
    v *= 1024;
  } else if (end && (*end == 'M' || *end == 'm')) {
    v *= 1024 * 1024;
  }
  return static_cast<size_t>(v);
}

std::vector<size_t> parse_sizes(const std::string& list) {
  std::vector<size_t> sizes;
  size_t start = 0;
  while (start <= list.size()) {
    size_t comma = list.find(',', start);
    if (comma == std::string::npos) {
      comma = list.size();
    }
    if (comma > start) {
      sizes.push_back(parse_size(list.substr(start, comma - start)));
    }
    start = comma + 1;
  }
  return sizes;
}

// Value of element i at iteration it on rank r: small integers, exact in
// every supported type, so the sum can be compared exactly.
inline float pattern(int rank, size_t i, int it) {
  return static_cast<float>((rank + 1) + static_cast<int>((i + it) % 7));
}

template <typename T>
void fill(void* buf, size_t n, int rank, int it) {
  T* p = static_cast<T*>(buf);
  for (size_t i = 0; i < n; i++) {
    p[i] = T(pattern(rank, i, it));
  }
}

template <typename T>
size_t check(const void* buf, size_t n, int nranks, int it) {
  const T* p = static_cast<const T*>(buf);
  size_t bad = 0;
  // sum over r of pattern(r, i, it)
  float base = static_cast<float>(nranks * (nranks + 1) / 2);
  for (size_t i = 0; i < n; i++) {
    float expect = base + static_cast<float>(nranks * ((i + it) % 7));
    if (static_cast<float>(p[i]) != expect) {
      bad++;
    }
  }
  return bad;
}

// The four element types this program uses (jaccl::dispatch_all_types also
// instantiates bool and complex, which the pattern does not fit).
template <typename F>
void dispatch(int dtype, F&& f) {
  switch (dtype) {
    case jaccl::UInt8:
      f(jaccl::type_identity<uint8_t>{});
      break;
    case jaccl::Float16:
      f(jaccl::type_identity<jaccl::float16_t>{});
      break;
    case jaccl::BFloat16:
      f(jaccl::type_identity<jaccl::bfloat16_t>{});
      break;
    default:
      f(jaccl::type_identity<float>{});
      break;
  }
}

double percentile(const std::vector<double>& sorted, double q) {
  size_t n = sorted.size();
  size_t rank = static_cast<size_t>(std::ceil(q * static_cast<double>(n)));
  rank = std::clamp<size_t>(rank, 1, n);
  return sorted[rank - 1];
}

} // namespace

int main(int argc, char** argv) {
  int warmup = 20;
  int iters_small = 2000;
  int iters_large = 200;
  size_t threshold = 32 * 1024;
  std::string size_list = "1,8K,14K,16K,32K,512K,16M";
  std::string dtype_str = "float32";
  bool all_ranks = false;

  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-w" && i + 1 < argc) {
      warmup = std::atoi(argv[++i]);
    } else if (a == "-n" && i + 1 < argc) {
      iters_small = std::atoi(argv[++i]);
    } else if (a == "-N" && i + 1 < argc) {
      iters_large = std::atoi(argv[++i]);
    } else if (a == "-t" && i + 1 < argc) {
      threshold = parse_size(argv[++i]);
    } else if (a == "-s" && i + 1 < argc) {
      size_list = argv[++i];
    } else if (a == "-d" && i + 1 < argc) {
      dtype_str = argv[++i];
    } else if (a == "-a") {
      all_ranks = true;
    } else {
      std::fprintf(stderr, "usage: %s [-w n] [-n n] [-N n] [-t bytes] "
                   "[-s sizes] [-d float32|float16|bfloat16] [-a]\n", argv[0]);
      return a == "-h" ? 0 : 2;
    }
  }

  int dtype;
  size_t elem;
  if (dtype_str == "float32") {
    dtype = jaccl::Float32;
    elem = 4;
  } else if (dtype_str == "float16") {
    dtype = jaccl::Float16;
    elem = 2;
  } else if (dtype_str == "bfloat16") {
    dtype = jaccl::BFloat16;
    elem = 2;
  } else {
    std::fprintf(stderr, "unsupported dtype %s\n", dtype_str.c_str());
    return 2;
  }

  std::vector<size_t> sizes = parse_sizes(size_list);
  if (sizes.empty()) {
    std::fprintf(stderr, "no sizes\n");
    return 2;
  }
  size_t max_bytes = *std::max_element(sizes.begin(), sizes.end());

  auto group = jaccl::init(/* strict= */ true);
  int rank = group->rank();
  int nranks = group->size();
  bool print = all_ranks || rank == 0;

  std::vector<char> in(max_bytes);
  std::vector<char> out(max_bytes);
  uint64_t total_errors = 0;

  if (print) {
    std::printf("# JACCL all_sum latency distribution, rank %d of %d\n", rank,
                nranks);
    std::printf("# dtype %s, warm-up %d, iterations %d up to %zu B, %d above, "
                "out of place, every output checked\n",
                dtype_str.c_str(), warmup, iters_small, threshold, iters_large);
    std::printf("%-10s %-8s %6s %9s %9s %9s %9s %9s %9s %9s %7s\n", "#bytes",
                "dtype", "iters", "min_us", "p50_us", "p90_us", "p99_us",
                "p99.9_us", "max_us", "mean_us", "errors");
  }

  for (size_t bytes : sizes) {
    int dt = dtype;
    size_t es = elem;
    const char* dname = dtype_str.c_str();
    if (bytes % elem != 0) {
      dt = jaccl::UInt8;
      es = 1;
      dname = "uint8";
    }
    size_t count = bytes / es;
    int iters = bytes <= threshold ? iters_small : iters_large;
    std::vector<double> t_us;
    t_us.reserve(iters);
    uint64_t errors = 0;

    dispatch(dt, [&](auto type_tag) {
      using T = JACCL_GET_TYPE(type_tag);
      for (int it = 0; it < warmup + iters; it++) {
        fill<T>(in.data(), count, rank, it);
        auto t0 = std::chrono::steady_clock::now();
        group->all_sum(in.data(), out.data(), bytes, dt);
        auto t1 = std::chrono::steady_clock::now();
        errors += check<T>(out.data(), count, nranks, it);
        if (it >= warmup) {
          t_us.push_back(
              std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
      }
    });

    total_errors += errors;
    if (print) {
      double mean = 0;
      for (double t : t_us) {
        mean += t;
      }
      mean /= static_cast<double>(t_us.size());
      std::sort(t_us.begin(), t_us.end());
      std::printf(
          "%-10zu %-8s %6d %9.2f %9.2f %9.2f %9.2f %9.2f %9.2f %9.2f %7llu\n",
          bytes, dname, iters, t_us.front(), percentile(t_us, 0.50),
          percentile(t_us, 0.90), percentile(t_us, 0.99),
          percentile(t_us, 0.999), t_us.back(), mean,
          static_cast<unsigned long long>(errors));
      std::fflush(stdout);
    }
  }

  // Errors summed over all ranks.
  uint64_t sum_errors = 0;
  group->all_sum(&total_errors, &sum_errors, sizeof(sum_errors),
                 jaccl::UInt64);
  if (print) {
    std::printf("# element errors, all ranks: %llu -> %s\n",
                static_cast<unsigned long long>(sum_errors),
                sum_errors == 0 ? "OK" : "FAIL");
  }
  return sum_errors == 0 ? 0 : 1;
}
