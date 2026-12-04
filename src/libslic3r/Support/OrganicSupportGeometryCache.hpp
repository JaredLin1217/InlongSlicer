#ifndef slic3r_OrganicSupportGeometryCache_hpp_
#define slic3r_OrganicSupportGeometryCache_hpp_

#include "../ClipperUnionOffset.hpp"
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>
#include <algorithm>
#include <cfenv>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <vector>
#if defined(__SSE2__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

namespace Slic3r::TreeSupport3D {

// The key is the complete ordered operand stream, including polygon seams,
// winding and effective floating-point parameters. Fingerprints only select a
// bucket: a collision always receives a full coordinate comparison.
class OrganicSupportGeometryCache {
public:
    enum class Operation : unsigned char { Union, Offset, UnionOffset };
    using Result = std::shared_ptr<const Polygons>;
private:
    struct Preparation {
        std::shared_ptr<const PreparedPolygonUnion> kernel;
        Result polygons;
    };
public:
    struct Request {
        Operation operation{Operation::Union};
        float delta{0.f};
        JoinType join{jtRound};
        double limit{0.};
        Polygons input;
        uint64_t scale_bits{0};
        int rounding{0};
        unsigned sse_control{0};
        static Request united(Polygons input) {
            return {Operation::Union, 0.f, jtRound, 0., std::move(input)};
        }
        static Request offset(Polygons input, float delta, JoinType join, double limit) {
            return {Operation::Offset, delta, join, limit, std::move(input)};
        }
        static Request united_offset(Polygons input, float delta, JoinType join, double limit) {
            return {Operation::UnionOffset, delta, join, limit, std::move(input)};
        }
    };
    explicit OrganicSupportGeometryCache(size_t bytes, unsigned workers = 1)
        : m_limit(bytes), m_workers(bytes ? std::max(1u, workers) : 1u) {}


    static bool same_polygons(const Polygons &a, const Polygons &b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i].points != b[i].points) return false;
        return true;
    }
    static size_t vertices(const Polygons &input) {
        size_t count = 0;
        for (const Polygon &polygon : input) count += polygon.size();
        return count;
    }
    static Polygons calculate(const Request &request) {
        return calculate(request, request.input);
    }

    // Nothing here may publish paths or access a mutable branch/provider cache.
    // Each slot owns its input and output; the caller consumes original order.
    template<class Function>
    void independent(size_t count, size_t work_vertices, Function &&function, size_t min_work_vertices = 8192) {
        if (count < 2 || work_vertices < min_work_vertices || m_workers < 2) {
            for (size_t i = 0; i < count; ++i) function(i);
            return;
        }
        if (!m_arena) m_arena = std::make_unique<tbb::task_arena>(int(m_workers));
        std::fenv_t parent;
        std::fegetenv(&parent);
#if defined(__SSE2__) || defined(_M_X64)
        const unsigned parent_sse = _mm_getcsr();
#endif
        m_arena->execute([&] {
            tbb::parallel_for(tbb::blocked_range<size_t>(0, count, 1), [&](const auto &range) {
                std::fenv_t previous;
                std::fegetenv(&previous);
#if defined(__SSE2__) || defined(_M_X64)
                const unsigned previous_sse = _mm_getcsr();
#endif
                struct Restore {
                    std::fenv_t previous;
#if defined(__SSE2__) || defined(_M_X64)
                    unsigned sse;
#endif
                    ~Restore() {
                        std::fesetenv(&previous);
#if defined(__SSE2__) || defined(_M_X64)
                        _mm_setcsr(sse);
#endif
                    }
                } restore{previous
#if defined(__SSE2__) || defined(_M_X64)
                    , previous_sse
#endif
                };
                std::fesetenv(&parent);
#if defined(__SSE2__) || defined(_M_X64)
                _mm_setcsr(parent_sse);
#endif
                for (size_t i = range.begin(); i != range.end(); ++i) function(i);
            });
        });
    }

    std::vector<Result> evaluate(std::vector<Request> requests) {
        if (requests.size() == 1) {
            Request &request = requests.front();
            return {evaluate_scalar(std::move(request), request.input)};
        }
        std::vector<Result> output(requests.size());
        if (!m_limit) {
            for (size_t i = 0; i < requests.size(); ++i)
                output[i] = std::make_shared<Polygons>(calculate(requests[i]));
            return output;
        }

        struct Job {
            uint64_t hash;
            std::vector<size_t> requests;
            EntryPtr entry;
            Preparation normalized;
        };
        std::vector<Job> jobs;
        jobs.reserve(requests.size());
        Request environment;
        read_environment(environment);
        size_t work = 0;
        for (size_t i = 0; i < requests.size(); ++i) {
            Request &request = requests[i];
            request.scale_bits = environment.scale_bits;
            request.rounding = environment.rounding;
            request.sse_control = environment.sse_control;
            const uint64_t hash = hash_input(request, request.input);
            const EntryPtr entry = find(hash, request, request.input);
            if (entry) output[i] = entry->result(request);
            if (output[i]) continue;

            auto job = std::find_if(jobs.begin(), jobs.end(), [&](const Job &job) {
                return job.hash == hash && same_polygons(request.input, requests[job.requests.front()].input);
            });
            if (job == jobs.end()) {
                jobs.push_back({hash, {i}, entry, entry ? entry->normalized : Preparation{}});
                work += vertices(request.input);
            } else job->requests.push_back(i);
        }
        independent(jobs.size(), work, [&](size_t index) {
            Job &job = jobs[index];
            const Request &first = requests[job.requests.front()];
            const bool share_union = has_reusable_input(job.entry) ||
                std::any_of(job.requests.begin() + 1, job.requests.end(), [&](size_t i) {
                    return !same_operation(first, requests[i]);
                });
            for (auto it = job.requests.begin(); it != job.requests.end(); ++it) {
                const Request &request = requests[*it];
                const auto prior = std::find_if(job.requests.begin(), it, [&](size_t previous) {
                    return same_operation(request, requests[previous]);
                });
                output[*it] = prior == it ? evaluate_prepared(request, request.input, job.normalized, share_union) : output[*prior];
            }
        });
        // The immutable kernels run in parallel. Cache updates retain input
        // order and leave ownership and extrusion publication to callers.
        for (Job &job : jobs) {
            const Request &first = requests[job.requests.front()];
            EntryPtr entry = publish_input(job.hash, first, first.input, job.entry);
            if (!entry) continue;
            retain_normalized(*entry, job.normalized);
            for (size_t index : job.requests)
                retain_result(*entry, requests[index], output[index]);
        }
        return output;
    }

    Result united(const Polygons &input) {
        return evaluate_scalar(Request::united({}), input);
    }
    Result offset(const Polygons &input, float delta, JoinType join = jtRound, double limit = scale_(.001)) {
        return evaluate_scalar(Request::offset({}, delta, join, limit), input);
    }

    Result offset_union(const Polygons &input, float delta, JoinType join = jtRound, double limit = scale_(.001)) {
        return evaluate_scalar(Request::united_offset({}, delta, join, limit), input);
    }

private:
    struct Answer { Request parameters; Result polygons; };
    struct Entry {
        uint64_t hash{0};
        Request source;
        Preparation normalized;
        std::vector<Answer> answers;
        size_t bytes{0};
        bool retained{false};

        Result result(const Request &operation) const {
            if (operation.operation == Operation::Union) return normalized.polygons;
            for (const Answer &answer : answers)
                if (same_operation(operation, answer.parameters)) return answer.polygons;
            return {};
        }
    };
    using EntryPtr = std::shared_ptr<Entry>;

    static Polygons calculate(const Request &request, const Polygons &input) {
        switch (request.operation) {
        case Operation::Union: return union_(input);
        case Operation::Offset: return Slic3r::offset(input, request.delta, request.join, request.limit);
        case Operation::UnionOffset:
            return Slic3r::offset_union(input, request.delta, request.join, request.limit);
        }
        throw std::logic_error("Unknown organic geometry operation");
    }

    static void read_environment(Request &request) {
        request.scale_bits=bits(SCALING_FACTOR);
        request.rounding=std::fegetround();
#if defined(__SSE2__) || defined(_M_X64)
        request.sse_control=_mm_getcsr() & ~63u; // Ignore sticky exception status.
#endif
    }

    static bool has_reusable_input(const EntryPtr &entry) {
        return entry && (entry->normalized.kernel || entry->normalized.polygons || !entry->answers.empty());
    }

    static Result evaluate_prepared(const Request &request, const Polygons &input, Preparation &normalized,
                                    bool share_union) {
        // Preserve the fused kernel on the first operation for this input.
        // Retain a separate normalization only once another operation can
        // actually consume it, regardless of candidate height or plane.
        if (!share_union) {
            auto value = std::make_shared<Polygons>(calculate(request, input));
            if (request.operation == Operation::Union) normalized.polygons = value;
            return value;
        }
        if (request.operation == Operation::Offset)
            return std::make_shared<Polygons>(Slic3r::offset(input, request.delta, request.join, request.limit));
        if (!normalized.kernel)
            normalized.kernel = std::make_shared<PreparedPolygonUnion>(input);
        if (request.operation == Operation::Union) {
            if (!normalized.polygons)
                normalized.polygons = std::make_shared<Polygons>(normalized.kernel->polygons());
            return normalized.polygons;
        }
        return std::make_shared<Polygons>(normalized.kernel->offset(request.delta, request.join, request.limit));
    }

    Result evaluate_scalar(Request &&request, const Polygons &input) {
        if (!m_limit) return std::make_shared<Polygons>(calculate(request, input));
        read_environment(request);
        const uint64_t hash = hash_input(request, input);
        EntryPtr entry = find(hash, request, input);
        if (entry)
            if (auto value = entry->result(request)) return value;
        Preparation normalized = entry ? entry->normalized : Preparation{};
        Result value = evaluate_prepared(request, input, normalized, has_reusable_input(entry));
        entry = publish_input(hash, request, input, entry);
        if (entry) {
            retain_normalized(*entry, normalized);
            retain_result(*entry, request, value);
        }
        return value;
    }

    EntryPtr find(uint64_t hash, const Request &request, const Polygons &input) const {
        const auto range = m_entries.equal_range(hash);
        for (auto it = range.first; it != range.second; ++it) {
            const Request &stored = it->second->source;
            if (same_environment(request, stored) && same_polygons(input, stored.input)) return it->second;
        }
        return {};
    }

    EntryPtr publish_input(uint64_t hash, const Request &request, const Polygons &input, EntryPtr entry) {
        try {
            if (entry && entry->retained) return entry;
            if (!entry) {
                const size_t bytes = sizeof(Entry) + polygon_bytes(input) + 128;
                if (bytes > m_limit) return {};
                entry = std::make_shared<Entry>();
                entry->hash = hash;
                entry->source = parameters(request);
                entry->source.input = input;
                entry->bytes = sizeof(Entry) + polygon_bytes(entry->source.input) + 128;
            }
            if (entry->bytes > m_limit) return {};
            while (m_bytes > m_limit - entry->bytes)
                evict_first();
            const auto position = m_entries.emplace(hash, entry);
            try { m_fifo.push_back(entry); }
            catch (...) { m_entries.erase(position); throw; }
            m_bytes += entry->bytes;
            entry->retained = true;
            return entry;
        } catch (const std::bad_alloc &) {
            return {};
        }
    }

    bool make_room(Entry &entry, size_t bytes) {
        if (bytes > m_limit - entry.bytes) return false;
        while (m_bytes > m_limit - bytes) {
            if (m_fifo.front().get() == &entry) return false;
            evict_first();
        }
        return true;
    }

    void retain_normalized(Entry &entry, const Preparation &normalized) {
        if (normalized.kernel && !entry.normalized.kernel) {
            const size_t bytes = normalized.kernel->allocated_bytes() + sizeof(PreparedPolygonUnion) + 32;
            if (make_room(entry, bytes)) {
                entry.normalized.kernel = normalized.kernel;
                entry.bytes += bytes;
                m_bytes += bytes;
            }
        }
        if (normalized.polygons && !entry.normalized.polygons) {
            const size_t bytes = polygon_bytes(*normalized.polygons) + sizeof(Polygons) + 32;
            if (make_room(entry, bytes)) {
                entry.normalized.polygons = normalized.polygons;
                entry.bytes += bytes;
                m_bytes += bytes;
            }
        }
    }

    void retain_result(Entry &entry, const Request &request, const Result &result) {
        if (request.operation == Operation::Union || entry.result(request)) return;
        const size_t bytes = polygon_bytes(*result) + sizeof(Polygons) + 2 * sizeof(Answer) + 32;
        if (!make_room(entry, bytes)) return;
        try {
            entry.answers.push_back({parameters(request), result});
            entry.bytes += bytes;
            m_bytes += bytes;
        } catch (const std::bad_alloc &) {}
    }

    static Request parameters(const Request &request) {
        return {request.operation, request.delta, request.join, request.limit, {},
                request.scale_bits, request.rounding, request.sse_control};
    }

    template<class T> static uint64_t bits(const T &value) {
        uint64_t result = 0;
        static_assert(sizeof(T) <= sizeof(result));
        std::memcpy(&result, &value, sizeof(T));
        return result;
    }
    static bool same_operation(const Request &a, const Request &b) {
        return a.operation == b.operation && bits(a.delta) == bits(b.delta) &&
            a.join == b.join && bits(a.limit) == bits(b.limit);
    }
    static bool same_environment(const Request &a, const Request &b) {
        return a.scale_bits == b.scale_bits && a.rounding == b.rounding && a.sse_control == b.sse_control;
    }
    static uint64_t hash_input(const Request &request, const Polygons &input) {
        uint64_t hash = 1469598103934665603ULL;
        auto add = [&](uint64_t word) { hash ^= word; hash *= 1099511628211ULL; };
        add(request.scale_bits);
        add(uint64_t(request.rounding));
        add(request.sse_control);
        add(input.size());
        for (const Polygon &polygon : input) {
            add(polygon.size());
            for (const Point &point : polygon.points) { add(uint64_t(point.x())); add(uint64_t(point.y())); }
        }
        return hash;
    }
    static size_t polygon_bytes(const Polygons &input) {
        size_t bytes = input.capacity() * sizeof(Polygon);
        for (const Polygon &polygon : input) bytes += polygon.points.capacity() * sizeof(Point);
        return bytes;
    }
    void evict_first() {
        const auto entry = m_fifo.front();
        auto range = m_entries.equal_range(entry->hash);
        for (auto it = range.first; it != range.second; ++it)
            if (it->second == entry) { m_entries.erase(it); break; }
        m_bytes -= entry->bytes;
        entry->retained = false;
        m_fifo.pop_front();
    }
    size_t m_limit, m_bytes{0};
    unsigned m_workers;
    std::unordered_multimap<uint64_t, std::shared_ptr<Entry>> m_entries;
    std::deque<std::shared_ptr<Entry>> m_fifo;
    std::unique_ptr<tbb::task_arena> m_arena;
};

} // namespace Slic3r::TreeSupport3D
#endif
