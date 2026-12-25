#include "paired_runner.hpp"
#include "baseline.hpp"
#include <ledgerforge/engine/serial_ledger.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <limits>
#include <chrono>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <sys/resource.h>
#endif

namespace ledgerforge::bench::runner {
namespace {
namespace fs=std::filesystem;
using Json=nlohmann::json;
using Clock=std::chrono::steady_clock;
using domain::Status;
using Ns=std::chrono::nanoseconds;
using engine::AccountRead;
using engine::OutcomeRead;

void require(bool condition,const char* message) {
    if(!condition) throw std::runtime_error(message);
}
std::ostream& checked(std::ostream& out) {
    if(!out) throw std::ios_base::failure("benchmark output failed");
    return out;
}
template<class F> void output_file(const fs::path& path,F write) {
    std::ofstream out(path,std::ios::binary);
    out.exceptions(std::ios::badbit|std::ios::failbit);
    write(out);out.flush();out.close();
}
void json_file(const fs::path& path,const Json& value) {
    output_file(path,[&](std::ostream& out){out<<value.dump(2)<<'\n';});
}
std::string phase_name(Phase p) {
    return p==Phase::setup?"setup":p==Phase::warmup?"warmup":"timed";
}
std::string op_name(Operation op) {
    switch(op) {
    case Operation::create_account:return "create_account";
    case Operation::transfer:return "transfer";
    case Operation::get_account:return "get_account";
    case Operation::get_outcome:return "get_outcome";
    case Operation::get_status:return "get_status";
    }
    throw std::logic_error("operation");
}
std::string disposition_name(Disposition d) {
    switch(d) {
    case Disposition::response:return "response";
    case Disposition::ambiguous:return "ambiguous";
    case Disposition::cancelled_no_effect:return "cancelled_no_effect";
    case Disposition::blocked_dependency:return "blocked_dependency";
    }
    throw std::logic_error("disposition");
}
std::uint64_t ns(Clock::time_point a,Clock::time_point b) {
    return static_cast<std::uint64_t>(elapsed_ns(a,b).count());
}
std::string sync_name(storage::DirectorySyncResult r) {
    return r==storage::DirectorySyncResult::synced?"synced":"unsupported_on_windows";
}
Json barriers(storage::DirectorySyncResult dir,storage::DirectorySyncResult parent) {
    return {{"ledger_directory",sync_name(dir)},{"parent_directory",sync_name(parent)}};
}
struct Observation {
    std::optional<Sample> sample;
    std::optional<domain::Amount> balance;
    std::optional<domain::Receipt> receipt;
    std::optional<domain::LedgerInfo> info;
    std::optional<std::size_t> group;
};
bool equal_observation(const Observation& a,const Observation& b) {
    if(a.sample.has_value()!=b.sample.has_value()) return false;
    if(a.sample) {
        const auto& x=*a.sample;const auto& y=*b.sample;
        if(x.index!=y.index||x.operation!=y.operation||x.disposition!=y.disposition||
           x.status!=y.status||x.sequence!=y.sequence||x.replayed!=y.replayed) return false;
    }
    return a.balance==b.balance&&a.receipt==b.receipt&&a.info==b.info&&a.group==b.group;
}
struct PhaseStats {
    std::optional<std::uint64_t> wall_ns;
    std::array<std::size_t,65> histogram{};
    std::size_t fresh_groups=0,no_fresh_groups=0,unknown_groups=0;
};
Json phase_json(const PhaseStats& p) {
    Json hist=Json::object();
    for(std::size_t i=1;i<p.histogram.size();++i) if(p.histogram[i])
        hist[std::to_string(i)]=p.histogram[i];
    return {{"wall_ns",p.wall_ns?Json(*p.wall_ns):Json(nullptr)},
            {"actual_group_histogram",hist},{"logical_fresh_commit_groups",p.fresh_groups},
            {"no_fresh_groups",p.no_fresh_groups},{"unknown_groups",p.unknown_groups},
            {"physical_flush_count",nullptr}};
}
std::size_t phase_index(Phase p) {return static_cast<std::size_t>(p);}

class Adapter {
public:
    Adapter(bool sqlite,std::size_t group):sqlite_(sqlite),group_(group){}
    bool live() const noexcept {return lf_||sq_;}
    void initialize(const fs::path& path,domain::Amount supply) {
        if(sqlite_) {
            auto r=sqlite::Baseline::initialize(path,supply,sqlite::Limits{{},group_});
            sq_=std::move(r.ledger);namespace_=barriers(r.ledger_directory_sync,r.parent_directory_sync);
        } else {
            auto r=engine::SerialLedger::initialize(path,supply,serial_limits());
            lf_=std::move(r.ledger);namespace_=barriers(r.ledger_directory_sync,r.parent_directory_sync);
        }
    }
    void reopen(const fs::path& path) {
        if(sqlite_) {
            auto r=sqlite::Baseline::open_existing(path,sqlite::Limits{{},group_});
            sq_=std::move(r.ledger);namespace_=barriers(r.ledger_directory_sync,r.parent_directory_sync);
        } else {
            auto r=engine::SerialLedger::open_existing(path,serial_limits());
            lf_=std::move(r.ledger);namespace_={{"ledger_directory","not_returned_by_open_api"},{"parent_directory","not_returned_by_open_api"}};
            require(!r.repaired_tail,"unexpected repaired tail after clean benchmark close");
        }
    }
    void submit(std::span<const domain::Mutation> group,std::span<domain::Decision> out) {
        require(out.size()==group.size(),"group buffer size");
        if(sqlite_) {
            const auto decisions=sq_->submit_batch(group);
            require(decisions.size()==out.size(),"SQLite group cardinality");
            std::copy(decisions.begin(),decisions.end(),out.begin());
        } else {
            const auto decisions=lf_->submit_group(group);
            const auto view=decisions.view();
            require(view.size()==out.size(),"LedgerForge group cardinality");
            std::copy(view.begin(),view.end(),out.begin());
        }
    }
    AccountRead account(domain::AccountId id) {
        return sqlite_?sq_->get_account(id):lf_->get_account(id);
    }
    OutcomeRead outcome(const domain::RequestId& id) {
        return sqlite_?sq_->get_outcome(id):lf_->get_outcome(id);
    }
    domain::LedgerInfo status() {return sqlite_?sq_->get_status():lf_->get_status();}
    Json runtime() const {
        if(!sqlite_) return {{"native_flush_policy","append + native sync for fresh groups"},
            {"physical_wal_byte_cap",serial_limits().journal_limits.max_wal_bytes}};
        const auto& r=sq_->runtime_info();
        return {{"version",r.version},{"source_id",r.source_id},{"compile_options",r.compile_options},
            {"vfs",r.vfs},{"journal_mode",r.journal_mode},{"synchronous",r.synchronous},
            {"wal_autocheckpoint",r.wal_autocheckpoint},{"physical_wal_byte_cap",nullptr}};
    }
    const Json& namespace_sync() const{return namespace_;}
    void close() {
        if(sq_) {auto owner=std::move(sq_);owner->close();}
        if(lf_) {auto owner=std::move(lf_);owner->close();}
    }
private:
    engine::SerialLimits serial_limits() const {
        engine::SerialLimits result{};
        result.journal_limits.max_group_records=group_;return result;
    }
    bool sqlite_;
    std::size_t group_;
    Json namespace_;
    std::unique_ptr<engine::SerialLedger> lf_;
    std::unique_ptr<sqlite::Baseline> sq_;
};

bool prerequisite(const TraceItem& item,const std::vector<Observation>& observations) {
    if(!item.predecessor) return true;
    const auto& p=*item.predecessor;
    if(p.index>=item.index) throw std::logic_error("invalid trace predecessor");
    const auto& sample=observations[p.index].sample;
    return sample&&sample->disposition==Disposition::response&&sample->status&&
        domain::is_durable_outcome(*sample->status)&&
        (p.required==Dependency::terminal||*sample->status==Status::applied);
}
bool normal_result(const TraceItem& item,const Sample& s) {
    if(s.disposition!=Disposition::response || !s.status) return false;
    if(item.phase==Phase::setup) return *s.status==Status::applied&&!s.replayed;
    return domain::is_durable_outcome(*s.status)||*s.status==Status::id_conflict||
        *s.status==Status::ok||*s.status==Status::not_found;
}
Sample result_sample(const TraceItem& item,Clock::time_point start,Clock::time_point end,
    Disposition disposition,std::optional<Status> status={},std::optional<domain::CommitSeq> sequence={},bool replay=false) {
    return {item.index,operation_of(item.command),disposition,status,sequence,replay,elapsed_ns(start,end)};
}

void execute_phase(Adapter& backend,const Workload& w,Phase phase,std::size_t group_cap,
    std::size_t& pos,std::size_t& group_id,std::vector<Observation>& observed,
    LatencyCollector& collector,PhaseStats& stats,std::string& failure) {
    if(!failure.empty()) return;
    const auto phase_start=Clock::now();
    const auto record=[&](Sample sample) {
        observed[sample.index].sample=sample;
        if(phase==Phase::timed) {
            try{collector.record(sample);}catch(...){failure="invalid or unrecordable measured sample";}
        }
    };
    while(pos<w.items.size()&&w.items[pos].phase==phase&&failure.empty()) {
        const auto& item=w.items[pos];
        const auto start=Clock::now();
        if(!prerequisite(item,observed)) {
            record(result_sample(item,start,Clock::now(),Disposition::blocked_dependency));
            failure="dependency not satisfied";++pos;break;
        }
        if(std::holds_alternative<domain::Mutation>(item.command)) {
            std::array<domain::Mutation,64> group{};
            std::array<domain::Decision,64> decisions{};
            std::array<Clock::time_point,64> starts{};
            std::size_t n=0;
            while(n<group_cap&&pos+n<w.items.size()) {
                const auto& candidate=w.items[pos+n];
                const auto* mutation=std::get_if<domain::Mutation>(&candidate.command);
                if(candidate.phase!=phase||!mutation) break;
                const auto selected=n==0?start:Clock::now();
                // Stop group assembly before a dependent job whose
                // predecessor is not yet a completed actual response.
                if(!prerequisite(candidate,observed)) break;
                group[n]=*mutation;starts[n]=selected;++n;
            }
            require(n>0,"empty selected group");
            ++stats.histogram[n];
            const auto id=group_id++;
            try {
                backend.submit(std::span(group).first(n),std::span(decisions).first(n));
            } catch(...) {
                const auto end=Clock::now();++stats.unknown_groups;
                for(std::size_t j=0;j<n;++j) {
                    observed[pos+j].group=id;
                    record(result_sample(w.items[pos+j],starts[j],end,Disposition::ambiguous));
                }
                pos+=n;failure="backend mutation group failed; outcome uncertain";break;
            }
            const auto end=Clock::now();
            bool fresh=false;
            for(std::size_t j=0;j<n;++j) {
                const auto& d=decisions[j];
                const auto& candidate=w.items[pos+j];
                observed[pos+j].group=id;
                if(d.needs_record) failure="uncommitted group result";
                auto sample=result_sample(candidate,starts[j],end,Disposition::response,d.status,d.sequence,d.replayed);
                record(sample);
                if(domain::is_durable_outcome(d.status)&&!d.replayed) fresh=true;
                if(!normal_result(candidate,sample)) failure="unexpected backend group outcome";
            }
            if(fresh) ++stats.fresh_groups; else ++stats.no_fresh_groups;
            pos+=n;
        } else {
            auto& o=observed[pos];std::optional<Status> status;std::optional<domain::CommitSeq> sequence;
            try {
                if(const auto* a=std::get_if<transport::GetAccount>(&item.command)) {
                    const auto read=backend.account(a->account_id);
                    require(read.account_id==a->account_id,"account ID mismatch");
                    o.balance=read.balance;sequence=read.observed_seq;
                    status=read.balance?Status::ok:Status::not_found;
                } else if(const auto* r=std::get_if<transport::GetOutcome>(&item.command)) {
                    const auto read=backend.outcome(r->request_id);
                    require(read.request_id==r->request_id,"receipt ID mismatch");
                    o.receipt=read.receipt;sequence=read.observed_seq;
                    status=read.receipt?Status::ok:Status::not_found;
                } else {
                    o.info=backend.status();sequence=o.info->sequence;status=Status::ok;
                }
            } catch(...) {
                const auto end=Clock::now();
                record(result_sample(item,start,end,Disposition::ambiguous));
                ++pos;failure="backend read failed";break;
            }
            auto sample=result_sample(item,start,Clock::now(),Disposition::response,status,sequence);
            record(sample);
            if(!normal_result(item,sample)) failure="unexpected backend read outcome";
            ++pos;
        }
    }
    stats.wall_ns=ns(phase_start,Clock::now());
}

void verify_observations(const Workload& w,const std::vector<Observation>& observed,domain::Ledger& oracle) {
    for(const auto& item:w.items) {
        const auto& o=observed[item.index];
        require(o.sample&&o.sample->disposition==Disposition::response,"missing verified response");
        const auto& sample=*o.sample;
        if(const auto* m=std::get_if<domain::Mutation>(&item.command)) {
            const auto prepared=oracle.prepare(*m);
            if(prepared.decision.needs_record) oracle.apply(prepared);
            const auto& d=prepared.decision;
            require(sample.status==d.status&&sample.sequence==d.sequence&&sample.replayed==d.replayed,
                "mutation differs from reviewed FIFO domain oracle");
        } else if(const auto* a=std::get_if<transport::GetAccount>(&item.command)) {
            const auto balance=oracle.balance(a->account_id);
            require(o.balance==balance&&sample.sequence==oracle.info().sequence&&
                sample.status==(balance?Status::ok:Status::not_found),"account read oracle mismatch");
        } else if(const auto* r=std::get_if<transport::GetOutcome>(&item.command)) {
            const auto receipt=oracle.outcome(r->request_id);
            require(o.receipt==receipt&&sample.sequence==oracle.info().sequence&&
                sample.status==(receipt?Status::ok:Status::not_found),"receipt read oracle mismatch");
        } else {
            require(o.info==oracle.info()&&sample.status==Status::ok&&
                sample.sequence==oracle.info().sequence,"status read oracle mismatch");
        }
    }
}
void verify_state(Adapter& backend,const Workload& w,const domain::Ledger& oracle) {
    require(backend.status()==oracle.info(),"final ledger info mismatch");
    for(domain::AccountId id=0;id<=w.config.accounts+2;++id) {
        const auto read=backend.account(id);
        require(read.account_id==id&&read.balance==oracle.balance(id)&&read.observed_seq==oracle.info().sequence,
            "final account state mismatch");
    }
    std::set<domain::RequestId> ids;
    for(const auto& item:w.items) if(const auto* m=std::get_if<domain::Mutation>(&item.command)) ids.insert(m->request_id);
    for(const auto& id:ids) {
        const auto read=backend.outcome(id);
        require(read.request_id==id&&read.receipt==oracle.outcome(id)&&read.observed_seq==oracle.info().sequence,
            "final receipt state mismatch");
    }
}
Json file_sizes(const fs::path& dir) {
    Json out=Json::object();std::uint64_t total=0;
    for(const auto* name:{"ledger.wal","ledger.lock","ledger.sqlite3","ledger.sqlite3-wal","ledger.sqlite3-shm","ledger.sqlite3-journal"}) {
        const auto p=dir/name;std::error_code ec;
        const auto st=fs::symlink_status(p,ec);
        std::uint64_t size=0;
        if(st.type()==fs::file_type::not_found&&(!ec||ec==std::errc::no_such_file_or_directory)) {}
        else {
            require(!ec&&fs::is_regular_file(st),"unexpected benchmark file type");
            size=fs::file_size(p);
            require(size<=std::numeric_limits<std::uint64_t>::max()-total,"file size overflow");
        }
        total+=size;out[name]=size;
    }
    out["total_apparent_bytes"]=total;return out;
}
std::string compiler() {
#ifdef _MSC_VER
    return "MSVC "+std::to_string(_MSC_FULL_VER);
#elif defined(__VERSION__)
    return __VERSION__;
#else
    return "unknown";
#endif
}
std::string os() {
#ifdef _WIN32
    return "Windows";
#elif defined(__linux__)
    return "Linux";
#else
    return "unknown";
#endif
}
Json rss(bool paired) {
    if(paired) return {{"peak_process_rss_bytes",nullptr},{"reason","paired same-process sanity run; no per-backend RSS isolation"}};
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    if(GetProcessMemoryInfo(GetCurrentProcess(),&counters,sizeof(counters)))
        return {{"peak_process_rss_bytes",static_cast<std::uint64_t>(counters.PeakWorkingSetSize)},
            {"scope","whole process peak working set"}};
#elif defined(__linux__)
    rusage data{};
    if(getrusage(RUSAGE_SELF,&data)==0&&data.ru_maxrss>=0&&
        static_cast<std::uint64_t>(data.ru_maxrss)<=std::numeric_limits<std::uint64_t>::max()/1024)
        return {{"peak_process_rss_bytes",static_cast<std::uint64_t>(data.ru_maxrss)*1024},
            {"scope","whole process peak RSS; Linux ru_maxrss KiB"}};
#endif
    return {{"peak_process_rss_bytes",nullptr},{"reason","platform measurement unavailable"}};
}
std::string payload(const domain::Mutation& m) {
    if(const auto* c=std::get_if<domain::CreateAccount>(&m.payload))
        return "create:"+std::to_string(c->account_id);
    const auto& t=std::get<domain::Transfer>(m.payload);
    return "transfer:"+std::to_string(t.from)+":"+std::to_string(t.to)+":"+std::to_string(t.amount);
}
void write_observations(std::ostream& out,const Workload& w,const std::vector<Observation>& observations) {
    checked(out)<<"index,phase,operation,disposition,status,sequence,replayed,duration_ns,group,balance,receipt_id,receipt_seq,receipt_status,receipt_payload,supply,account_count,mutation_count\n";
    for(const auto& item:w.items) {
        const auto& o=observations[item.index];
        checked(out)<<item.index<<','<<phase_name(item.phase)<<','<<op_name(operation_of(item.command))<<',';
        if(o.sample) {
            const auto& s=*o.sample;out<<disposition_name(s.disposition)<<',';
            if(s.status) out<<domain::status_name(*s.status);
            out<<',';if(s.sequence) out<<*s.sequence;
            out<<',';if(s.disposition==Disposition::response) out<<(s.replayed?"true":"false");
            out<<','<<s.elapsed.count();
        } else out<<"not_run_after_failure,,,,";
        out<<',';if(o.group) out<<*o.group;
        out<<',';if(o.balance) out<<*o.balance;
        if(o.receipt) {
            const auto& r=*o.receipt;
            out<<','<<domain::format_request_id(r.mutation.request_id)<<','<<r.sequence<<','<<domain::status_name(r.status)<<','<<payload(r.mutation);
        } else out<<",,,,";
        if(o.info) out<<','<<o.info->supply<<','<<o.info->account_count<<','<<o.info->mutation_count;
        else out<<",,,";
        checked(out)<<'\n';
    }
}
Json optional_ns(const std::optional<std::uint64_t>& value){return value?Json(*value):Json(nullptr);}
Json info_json(const domain::LedgerInfo& i) {
    return {{"supply",i.supply},{"sequence",i.sequence},{"account_count",i.account_count},{"mutation_count",i.mutation_count}};
}
Json summary_json(const Summary& s,std::uint64_t wall) {
    Json throughput=nullptr;
    if(wall) throughput={{"attempts_per_second",static_cast<double>(s.attempts)*1e9/static_cast<double>(wall)},
        {"fresh_applied_transfers_per_second",static_cast<double>(s.fresh_applied_transfer)*1e9/static_cast<double>(wall)}};
    return {{"attempts",s.attempts},{"responses",s.responses},{"fresh_terminal",s.fresh_terminal},
        {"fresh_applied_transfer",s.fresh_applied_transfer},{"fresh_applied_create",s.fresh_applied_create},
        {"fresh_rejected",s.fresh_rejected},{"replayed_terminal",s.replayed_terminal},
        {"replayed_rejected",s.replayed_rejected},{"conflicts",s.conflicts},{"read_ok",s.read_ok},
        {"read_missing",s.read_missing},{"transient",s.transient},{"ambiguous",s.ambiguous},
        {"cancelled_no_effect",s.cancelled_no_effect},{"blocked_dependency",s.blocked_dependency},
        {"p50_ns",optional_ns(s.latency.p50_ns)},{"p95_ns",optional_ns(s.latency.p95_ns)},
        {"p99_ns",optional_ns(s.latency.p99_ns)},{"throughput",throughput}};
}
struct RunResult {
    bool valid=false;
    std::string failure;
    std::vector<Observation> observations;
    std::array<PhaseStats,3> phases{};
};
RunResult run_one(const RunConfig& c,const Workload& w,bool sqlite_backend) {
    const auto dir=c.output/(sqlite_backend?"sqlite":"ledgerforge");
    if(!fs::create_directory(dir)) throw std::runtime_error("backend output exists");
    const auto data=dir/"data";
    RunResult result;result.observations.resize(w.items.size());
    LatencyCollector collector(w.config.timed_attempts);
    Adapter adapter(sqlite_backend,c.group_size);
    Json report={{"backend",sqlite_backend?"sqlite":"ledgerforge"},{"mode","single_caller_direct_group"},
        {"producers",1},{"group_size_limit",c.group_size},{"valid",false},
        {"physical_flush_count",nullptr},{"filesystem_measurement","same output parent; actual FS type not independently measured"},
        {"disk_size_definition","apparent file lengths, not allocated blocks"}};
    Json runtime=nullptr;
    std::size_t pos=0,group_id=0;
    try {
        auto start=Clock::now();adapter.initialize(data,w.supply);
        report["init_ns"]=ns(start,Clock::now());runtime=adapter.runtime();
        report["init_namespace_barrier"]=adapter.namespace_sync();
        for(const auto phase:{Phase::setup,Phase::warmup,Phase::timed}) {
            execute_phase(adapter,w,phase,c.group_size,pos,group_id,result.observations,
                collector,result.phases[phase_index(phase)],result.failure);
            if(!result.failure.empty()) break;
            if(phase==Phase::warmup) report["post_warmup_files"]=file_sizes(data);
        }
        if(result.failure.empty()) {
            require(pos==w.items.size(),"incomplete trace");
            report["pre_close_files"]=file_sizes(data);
            domain::Ledger oracle(w.supply);
            verify_observations(w,result.observations,oracle);
            verify_state(adapter,w,oracle);
            report["final_info"]=info_json(oracle.info());
            start=Clock::now();adapter.close();report["close_ns"]=ns(start,Clock::now());
            report["post_close_files"]=file_sizes(data);
            start=Clock::now();adapter.reopen(data);report["recovery_ns"]=ns(start,Clock::now());
            report["reopen_namespace_barrier"]=adapter.namespace_sync();
            verify_state(adapter,w,oracle);
            report["reopened_info"]=info_json(adapter.status());
            start=Clock::now();adapter.close();report["reopen_close_ns"]=ns(start,Clock::now());
            const auto metrics=collector.summarize_complete(w);
            report["metrics"]=summary_json(metrics,*result.phases[2].wall_ns);
            output_file(dir/"samples.csv",[&](std::ostream& o){write_samples_csv(o,w,collector);});
            result.valid=true;
        }
    } catch(...) {
        if(result.failure.empty()) result.failure="backend, validation, or output failure";
    }
    if(adapter.live()) {
        try{adapter.close();}catch(...){if(result.failure.empty())result.failure="close failed";}
    }
    // Never-selected jobs deliberately remain absent samples, not invented
    // cancelled durations. Failed runs produce raw diagnostics only.
    report["valid"]=result.valid;
    report["failure"]=result.failure.empty()?Json(nullptr):Json(result.failure);
    if(!result.valid) report["metrics"]=nullptr;
    std::size_t selected_timed=0,not_run=0;
    for(const auto& item:w.items) {
        if(!result.observations[item.index].sample) ++not_run;
        else if(item.phase==Phase::timed) ++selected_timed;
    }
    report["selected_timed_attempts"]=selected_timed;
    report["recorded_valid_timed_samples"]=collector.samples().size();
    report["planned_timed_attempts"]=w.config.timed_attempts;
    report["not_run_after_failure"]=not_run;
    report["phase"]={{"setup",phase_json(result.phases[0])},{"warmup",phase_json(result.phases[1])},
        {"timed",phase_json(result.phases[2])}};
    report["rss"]=rss(c.backend==Backend::paired);
    report["runtime"]=runtime;
    output_file(dir/"observations.csv",[&](std::ostream& o){write_observations(o,w,result.observations);});
    RunMetadata m{sqlite_backend?"SQLite":"LedgerForge",
        sqlite_backend?(runtime.is_null()?"unverified (expected 3.55.0)":"3.55.0"):"0.1.0",sqlite_backend?"WAL/FULL, autocheckpoint disabled":"native sync per fresh group",
        c.revision,std::nullopt,os(),compiler(),std::nullopt,c.group_size,1};
    std::ostringstream metadata;write_metadata_json(metadata,w,m);
    auto meta=Json::parse(metadata.str());
    meta["revision_verification"]="caller-supplied label; measurement driver must verify build provenance";
#ifdef LEDGERFORGE_BENCH_BUILD_PROFILE
    meta["build_profile"]=LEDGERFORGE_BENCH_BUILD_PROFILE;
#else
#ifdef NDEBUG
    meta["build_profile"]="NDEBUG";
#else
    meta["build_profile"]="non-NDEBUG";
#endif
#endif
    meta["hardware_threads_reported"]=std::thread::hardware_concurrency();
    meta["runtime"]=runtime;
    meta["timing_mode"]="same single caller synchronous group; no worker/HTTP overhead";
    json_file(dir/"metadata.json",meta);json_file(dir/"summary.json",report);
    return result;
}
bool equal_results(const RunResult& a,const RunResult& b) {
    if(!a.valid||!b.valid||a.observations.size()!=b.observations.size())return false;
    for(std::size_t i=0;i<a.observations.size();++i)
        if(!equal_observation(a.observations[i],b.observations[i]))return false;
    for(std::size_t i=0;i<3;++i) {
        const auto& x=a.phases[i];const auto& y=b.phases[i];
        if(x.histogram!=y.histogram||x.fresh_groups!=y.fresh_groups||x.no_fresh_groups!=y.no_fresh_groups||
           x.unknown_groups!=y.unknown_groups)return false;
    }
    return true;
}
bool valid_config(const RunConfig& c) {
    if(c.workload.accounts>512||c.workload.warmup_attempts>5000||c.workload.timed_attempts>20000||
        (c.group_size!=1&&c.group_size!=8&&c.group_size!=32&&c.group_size!=64)||c.output.empty()||
        c.revision.size()!=40)return false;
    for(char ch:c.revision) if(!((ch>='0'&&ch<='9')||(ch>='a'&&ch<='f')))return false;
    return c.backend==Backend::paired||c.backend==Backend::ledgerforge||c.backend==Backend::sqlite;
}
} // namespace

int run(const RunConfig& c) {
    if(!valid_config(c))return 2;
    std::optional<Workload> maybe;
    try {maybe=generate(c.workload);}catch(const std::invalid_argument&){return 2;}
    const auto& w=*maybe;
    try {
        const auto output=fs::absolute(c.output).lexically_normal();
        const auto parent=output.parent_path();
        if(!fs::is_directory(parent))return 2;
        // Conservative availability guard, not a physical quota equivalence
        // or absolute prediction of SQLite page/WAL growth.
        const auto backends=c.backend==Backend::paired?2ULL:1ULL;
        const auto estimate=backends*(static_cast<std::uint64_t>(w.items.size())*65536ULL+16ULL*1024*1024);
        if(fs::space(parent).available<estimate)return 2;
        if(!fs::create_directory(output))return 2;
        RunConfig resolved=c;resolved.output=output;
        output_file(output/"trace.csv",[&](std::ostream& out){write_trace_csv(out,w);});
        if(c.backend==Backend::paired) {
            const auto lf=run_one(resolved,w,false),sq=run_one(resolved,w,true);
            const bool parity=equal_results(lf,sq);
            json_file(output/"comparison.json",{{"mode","paired_same_process_sanity"},
                {"trace_fnv1a64",std::to_string(trace_fingerprint(w))},
                {"valid",parity},{"same_ordered_outcomes_and_group_histogram",parity},
                {"comparative_performance_claim",false},
                {"reason",parity?Json("parity validated; measure separate interleaved processes for performance"):Json("invalid backend run or parity mismatch")}});
            return parity?0:1;
        }
        const auto result=run_one(resolved,w,c.backend==Backend::sqlite);
        json_file(output/"comparison.json",{{"mode","single_backend"},{"valid",result.valid},
            {"trace_fnv1a64",std::to_string(trace_fingerprint(w))},
            {"comparative_performance_claim",false},{"reason","requires another verified comparable run"}});
        return result.valid?0:1;
    } catch(...) {
        std::cerr<<"ledgerbench: run or output failed; do not compare performance\n";
        return 1;
    }
}
} // namespace ledgerforge::bench::runner
