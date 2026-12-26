#include <ledgerforge/bench/workload.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <limits>
#include <map>
#include <ostream>
#include <ratio>
#include <stdexcept>
#include <type_traits>

namespace ledgerforge::bench {
namespace {
bool mutation(Operation op) {
    return op==Operation::create_account || op==Operation::transfer;
}
bool transient(domain::Status s) {
    using domain::Status;
    return s==Status::invalid_request || s==Status::busy || s==Status::capacity ||
           s==Status::unavailable || s==Status::unsupported_version;
}
void validate(const Sample& s) {
    using domain::Status;
    if (s.index>=max_attempts || s.elapsed.count()<0)
        throw std::invalid_argument("sample index or duration");
    switch (s.operation) {
    case Operation::create_account: case Operation::transfer: case Operation::get_account:
    case Operation::get_outcome: case Operation::get_status: break;
    default: throw std::invalid_argument("sample operation");
    }
    if (s.disposition!=Disposition::response) {
        if ((s.disposition!=Disposition::ambiguous && s.disposition!=Disposition::cancelled_no_effect &&
             s.disposition!=Disposition::blocked_dependency) || s.status || s.sequence || s.replayed)
            throw std::invalid_argument("nonresponse result fields");
        return;
    }
    if (!s.status) throw std::invalid_argument("response missing status");
    const auto status=*s.status;
    if (transient(status)) {
        if (s.sequence || s.replayed) throw std::invalid_argument("transient fields");
        return;
    }
    if (!s.sequence || *s.sequence>domain::max_value) throw std::invalid_argument("sequence");
    if (mutation(s.operation)) {
        if (*s.sequence==0) throw std::invalid_argument("zero commit sequence");
        if (status==Status::id_conflict) {
            if (s.replayed) throw std::invalid_argument("conflict replay flag");
            return;
        }
        const bool compatible = status==Status::applied ||
            (s.operation==Operation::create_account && status==Status::account_exists) ||
            (s.operation==Operation::transfer &&
             (status==Status::account_not_found || status==Status::insufficient_funds || status==Status::balance_overflow));
        if (!compatible) throw std::invalid_argument("mutation status");
    } else {
        if (s.replayed || (status!=Status::ok &&
            (status!=Status::not_found || s.operation==Operation::get_status)))
            throw std::invalid_argument("read status or replay");
    }
}
std::string_view op_name(Operation op) {
    switch (op) {
    case Operation::create_account:return "create_account";
    case Operation::transfer:return "transfer";
    case Operation::get_account:return "get_account";
    case Operation::get_outcome:return "get_outcome";
    case Operation::get_status:return "get_status";
    }
    throw std::invalid_argument("op");
}
std::string_view disposition_name(Disposition value) {
    switch (value) {
    case Disposition::response:return "response";
    case Disposition::ambiguous:return "ambiguous";
    case Disposition::cancelled_no_effect:return "cancelled_no_effect";
    case Disposition::blocked_dependency:return "blocked_dependency";
    }
    throw std::invalid_argument("disposition");
}
void write_checked(std::ostream& out,std::string_view text) {
    out.write(text.data(),static_cast<std::streamsize>(text.size()));
    if (!out) throw std::ios_base::failure("benchmark output failed");
}
std::optional<std::uint64_t> percentile(const std::vector<std::uint64_t>& sorted,std::size_t p) {
    if (sorted.empty()) return std::nullopt;
    // n<=max_attempts, arithmetic fits; nearest rank = ceil(p*n/100).
    const auto n=sorted.size();
    const auto rank=(n/100)*p+((n%100)*p+99)/100;
    return sorted[rank-1];
}
std::string metadata_required(const std::string& value) {
    if (value.empty() || value.size()>512) throw std::invalid_argument("metadata text");
    return value;
}
nlohmann::json metadata_optional(const std::optional<std::string>& value) {
    return value ? nlohmann::json(metadata_required(*value)) : nlohmann::json(nullptr);
}
} // namespace

std::chrono::nanoseconds elapsed_ns(std::chrono::steady_clock::time_point start,
                                   std::chrono::steady_clock::time_point end) {
    using Dur=std::chrono::steady_clock::duration;
    using Rep=Dur::rep;
    using U=std::make_unsigned_t<Rep>;
    using Ratio=std::ratio_divide<Dur::period,std::nano>;
    static_assert(std::is_integral_v<Rep> && sizeof(U)<=sizeof(std::uint64_t));
    const auto a=start.time_since_epoch().count(), b=end.time_since_epoch().count();
    if (b<a) throw std::invalid_argument("negative elapsed time");
    // Difference in unsigned space avoids overflowing signed time_point
    // subtraction at its extrema. Reject overly large conversion safely.
    const auto ticks=static_cast<std::uint64_t>(static_cast<U>(b)-static_cast<U>(a));
    const auto num=static_cast<std::uint64_t>(Ratio::num), den=static_cast<std::uint64_t>(Ratio::den);
    const auto limit=static_cast<std::uint64_t>(std::numeric_limits<std::chrono::nanoseconds::rep>::max());
    const auto q=ticks/den, rem=ticks%den;
    if (q>limit/num || rem>std::numeric_limits<std::uint64_t>::max()/num)
        throw std::overflow_error("elapsed ns overflow");
    const auto whole=q*num, rest=(rem*num)/den;
    if (rest>limit-whole) throw std::overflow_error("elapsed ns overflow");
    return std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(whole+rest));
}

LatencyCollector::LatencyCollector(std::size_t capacity):capacity_(capacity) {
    if (capacity>max_attempts) throw std::invalid_argument("collector cap");
    samples_.reserve(capacity);
    indices_.reserve(capacity);
}
void LatencyCollector::record(Sample sample) {
    validate(sample);
    if (samples_.size()==capacity_) throw std::length_error("collector full");
    if (!indices_.insert(sample.index).second) throw std::invalid_argument("duplicate sample index");
    samples_.push_back(sample); // pre-reserved and trivially copied
}
void LatencyCollector::merge(const LatencyCollector& joined) {
    if (this==&joined) throw std::invalid_argument("self merge");
    if (joined.samples_.size()>capacity_-samples_.size()) throw std::length_error("merge cap");
    auto indices=indices_;
    for (const auto& sample:joined.samples_) {
        validate(sample);
        if (!indices.insert(sample.index).second) throw std::invalid_argument("duplicate merged index");
    }
    samples_.insert(samples_.end(),joined.samples_.begin(),joined.samples_.end());
    indices_.swap(indices);
}
void LatencyCollector::require_complete(const Workload& workload) const {
    // All timed attempts, including failed prerequisites, must be present
    // exactly once; no setup/warmup sample contributes to measured values.
    if (workload.items.size()>max_attempts || samples_.size()!=workload.config.timed_attempts) throw std::invalid_argument("missing timed samples");
    std::vector<const Sample*> by_index(workload.items.size(),nullptr);
    for (const auto& s:samples_) {
        if (s.index>=workload.items.size()) throw std::invalid_argument("sample index outside trace");
        const auto& item=workload.items[s.index];
        if (item.index!=s.index || item.phase!=Phase::timed || operation_of(item.command)!=s.operation)
            throw std::invalid_argument("sample trace mismatch");
        if (s.disposition==Disposition::blocked_dependency && !item.predecessor)
            throw std::invalid_argument("blocked attempt lacks predecessor");
        by_index[s.index]=&s;
    }
    for (const auto& s:samples_) {
        const auto& dep=workload.items[s.index].predecessor;
        if (!dep) continue;
        if (dep->index>=s.index) throw std::invalid_argument("invalid dependency index");
        // Setup/warmup are deliberately unmeasured; the runner must enforce
        // their actual terminal phase barriers. Timed dependencies can be
        // checked against the completed trace's recorded disposition.
        if (workload.items[dep->index].phase!=Phase::timed) continue;
        const auto* prior=by_index[dep->index];
        if (!prior) throw std::invalid_argument("missing timed prerequisite");
        const bool satisfied=prior->disposition==Disposition::response && prior->status &&
            domain::is_durable_outcome(*prior->status) &&
            (dep->required==Dependency::terminal || *prior->status==domain::Status::applied);
        if (satisfied==(s.disposition==Disposition::blocked_dependency))
            throw std::invalid_argument("dependency disposition mismatch");
        if (satisfied && s.disposition==Disposition::response && s.status &&
            domain::is_durable_outcome(*s.status) && !s.replayed &&
            (!s.sequence || !prior->sequence || *s.sequence<=*prior->sequence))
            throw std::invalid_argument("fresh dependent sequence does not follow prerequisite");
    }
    // Validate the known response against the trace intent, not just its
    // operation shape. Otherwise broken idempotency could be reported as
    // extra successful fresh transfers. Transient/unknown/no-effect remain
    // honest measurements; order-dependent transfer success is not assumed.
    using domain::Status;
    // A real committed sequence uniquely identifies one mutation ID. Keep
    // consistency across all known receipts too, including aliases of
    // unmeasured warmup mutations, without forcing a global index order.
    struct KnownReceipt {
        domain::CommitSeq sequence;
        std::optional<Status> outcome;
    };
    std::map<domain::RequestId,KnownReceipt> known;
    std::map<domain::CommitSeq,domain::RequestId> sequence_ids;
    std::unordered_set<domain::CommitSeq> fresh_sequences;
    for (const auto& s:samples_) {
        if (s.disposition!=Disposition::response || transient(*s.status)) continue;
        const auto& item=workload.items[s.index];
        const auto status=*s.status;
        const auto require=[&](bool condition) {
            if (!condition) throw std::invalid_argument("response contradicts trace intent");
        };
        std::optional<std::size_t> origin;
        switch (item.intent) {
        case Intent::setup_create:
        case Intent::setup_fund:
            require(false); break; // setup is not measured
        case Intent::transfer_candidate:
            require(!s.replayed && (status==Status::applied || status==Status::insufficient_funds));
            break;
        case Intent::reject_missing:
            require(!s.replayed && status==Status::account_not_found); break;
        case Intent::reject_insufficient:
        case Intent::sticky_reject:
            require(!s.replayed && status==Status::insufficient_funds); break;
        case Intent::sticky_fund:
            require(!s.replayed && status==Status::applied); break;
        case Intent::repeat:
        case Intent::sticky_repeat:
            require(s.replayed && domain::is_durable_outcome(status) && item.predecessor.has_value());
            if (item.intent==Intent::sticky_repeat) {
                // Sticky retry depends on funding, which itself depends on
                // the original rejected receipt. Compare the original, not
                // the funding sequence.
                const auto& funding=workload.items[item.predecessor->index];
                require(funding.intent==Intent::sticky_fund && funding.predecessor.has_value() &&
                        funding.predecessor->index<funding.index);
                origin=funding.predecessor->index;
                require(workload.items[*origin].intent==Intent::sticky_reject &&
                        status==Status::insufficient_funds);
            } else origin=item.predecessor->index;
            break;
        case Intent::conflict:
            require(status==Status::id_conflict && !s.replayed && item.predecessor.has_value());
            origin=item.predecessor->index; break;
        case Intent::read_account:
        case Intent::read_status:
            require(status==Status::ok); break;
        case Intent::read_outcome:
            require(status==Status::ok && item.predecessor.has_value());
            origin=item.predecessor->index; break;
        }
        if (mutation(s.operation)) {
            const auto& id=std::get<domain::Mutation>(item.command).request_id;
            const auto seq=*s.sequence;
            const auto [seq_it,seq_inserted]=sequence_ids.emplace(seq,id);
            require(seq_inserted || seq_it->second==id);
            if (domain::is_durable_outcome(status) && !s.replayed)
                require(fresh_sequences.insert(seq).second);
            const auto outcome=domain::is_durable_outcome(status) ? s.status : std::nullopt;
            const auto [id_it,id_inserted]=known.emplace(id,KnownReceipt{seq,outcome});
            if (!id_inserted) {
                require(id_it->second.sequence==seq);
                if (id_it->second.outcome && outcome) require(id_it->second.outcome==outcome);
                if (outcome) id_it->second.outcome=outcome;
            }
        }
        if (!origin) continue;
        require(*origin<s.index && *origin<workload.items.size());
        const auto& original=workload.items[*origin];
        const auto* original_mutation=std::get_if<domain::Mutation>(&original.command);
        require(original_mutation!=nullptr);
        if (item.intent==Intent::read_outcome) {
            require(std::get<transport::GetOutcome>(item.command).request_id==original_mutation->request_id);
        } else {
            const auto& alias=std::get<domain::Mutation>(item.command);
            require(alias.request_id==original_mutation->request_id);
            require((alias==*original_mutation)==(item.intent!=Intent::conflict));
        }
        if (original.phase!=Phase::timed) continue; // receipt not measured; runner enforces barrier
        const auto* prior=by_index[*origin];
        require(prior && prior->disposition==Disposition::response && prior->status &&
                domain::is_durable_outcome(*prior->status) && !prior->replayed && prior->sequence);
        if (item.intent==Intent::read_outcome) require(*s.sequence>=*prior->sequence);
        else {
            require(s.sequence==prior->sequence);
            if (item.intent!=Intent::conflict) require(s.status==prior->status);
        }
    }
    const auto count=std::count_if(workload.items.begin(),workload.items.end(),
                                  [](const auto& item){return item.phase==Phase::timed;});
    if (static_cast<std::size_t>(count)!=samples_.size()) throw std::invalid_argument("timed coverage");
}
Summary LatencyCollector::summarize() const {
    using domain::Status;
    Summary result{};
    result.attempts=samples_.size();
    std::vector<std::uint64_t> latencies;
    latencies.reserve(samples_.size());
    for (const auto& s:samples_) {
        latencies.push_back(static_cast<std::uint64_t>(s.elapsed.count()));
        switch (s.disposition) {
        case Disposition::ambiguous: ++result.ambiguous; continue;
        case Disposition::cancelled_no_effect: ++result.cancelled_no_effect; continue;
        case Disposition::blocked_dependency: ++result.blocked_dependency; continue;
        case Disposition::response: ++result.responses; break;
        }
        const auto status=*s.status;
        if (transient(status)) ++result.transient;
        else if (status==Status::id_conflict) ++result.conflicts;
        else if (status==Status::ok) ++result.read_ok;
        else if (status==Status::not_found) ++result.read_missing;
        else if (s.replayed) {
            ++result.replayed_terminal;
            if (status!=Status::applied) ++result.replayed_rejected;
        } else {
            ++result.fresh_terminal;
            if (status!=Status::applied) ++result.fresh_rejected;
            else if (s.operation==Operation::transfer) ++result.fresh_applied_transfer;
            else ++result.fresh_applied_create;
        }
    }
    std::sort(latencies.begin(),latencies.end());
    result.latency={percentile(latencies,50),percentile(latencies,95),percentile(latencies,99)};
    return result;
}

Summary LatencyCollector::summarize_complete(const Workload& workload) const {
    require_complete(workload);
    return summarize();
}

void write_samples_csv(std::ostream& out,const Workload& workload,const LatencyCollector& results) {
    results.require_complete(workload);
    auto sorted=results.samples();
    std::sort(sorted.begin(),sorted.end(),[](const auto& a,const auto& b){return a.index<b.index;});
    write_checked(out,"version,seed,phase,index,operation,disposition,status,commit_seq,observed_seq,replayed,duration_ns\n");
    const auto prefix=std::to_string(trace_version)+","+std::to_string(workload.config.seed)+",timed,";
    for (const auto& s:sorted) {
        auto row=prefix+std::to_string(s.index)+","+std::string(op_name(s.operation))+","+
            std::string(disposition_name(s.disposition))+",";
        if (s.status) row+=domain::status_name(*s.status);
        row+=",";
        if (s.sequence && mutation(s.operation)) row+=std::to_string(*s.sequence);
        row+=",";
        if (s.sequence && !mutation(s.operation)) row+=std::to_string(*s.sequence);
        row+=",";
        if (s.disposition==Disposition::response && s.status && domain::is_durable_outcome(*s.status))
            row+=s.replayed?"true":"false";
        row+=","+std::to_string(s.elapsed.count())+"\n";
        write_checked(out,row);
    }
}
void write_metadata_json(std::ostream& out,const Workload& w,const RunMetadata& m) {
    if (m.batch_size==0 || m.batch_size>64 || m.producers==0 || m.producers>1024)
        throw std::invalid_argument("metadata batch/producers");
    // Existing reviewed JSON library provides strict UTF-8/escaping; uint64
    // identities appear in decimal strings to avoid JS precision loss.
    const nlohmann::json metadata={
        {"trace_version",trace_version},
        {"seed",std::to_string(w.config.seed)},
        {"trace_fnv1a64",std::to_string(trace_fingerprint(w))},
        {"accounts",w.config.accounts},{"initial_balance",std::to_string(w.config.initial_balance)},
        {"supply",std::to_string(w.supply)},{"warmup_attempts",w.config.warmup_attempts},
        {"timed_attempts",w.config.timed_attempts},{"hotspot_percent",w.config.hotspot_percent},
        {"backend",metadata_required(m.backend)},{"backend_version",metadata_required(m.backend_version)},
        {"durability_policy",metadata_required(m.durability_policy)},{"source_revision",metadata_required(m.source_revision)},
        {"hardware",metadata_optional(m.hardware)},{"os",metadata_optional(m.os)},
        {"compiler",metadata_optional(m.compiler)},{"filesystem",metadata_optional(m.filesystem)},
        {"batch_size",m.batch_size},{"producers",m.producers}
    };
    write_checked(out,metadata.dump()+"\n");
}
} // namespace ledgerforge::bench
