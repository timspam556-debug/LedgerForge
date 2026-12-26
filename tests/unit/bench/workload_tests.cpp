#include <ledgerforge/bench/workload.hpp>
#include <array>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
using namespace ledgerforge;
using namespace ledgerforge::bench;
using namespace std::chrono_literals;
namespace {
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; std::exit(1); } } while(false)

template<class F> void rejects(F&& f) {
    bool thrown=false;
    try { f(); } catch (const std::exception&) { thrown=true; }
    CHECK(thrown);
}

// Independent ordered-map oracle, cross-checked against the reviewed domain.
// Serial generation order only, not a promise about concurrent outcomes.
struct Oracle {
    explicit Oracle(domain::Amount initial):balances{{0,initial}},supply(initial){}
    std::map<domain::AccountId,domain::Amount> balances;
    std::map<domain::RequestId,domain::Receipt> receipts;
    domain::CommitSeq seq=0;
    domain::Amount supply;
    domain::Decision submit(const domain::Mutation& m) {
        using domain::Status;
        if (const auto it=receipts.find(m.request_id);it!=receipts.end()) {
            if (it->second.mutation==m) return {it->second.status,it->second.sequence,true,false};
            return {Status::id_conflict,it->second.sequence,false,false};
        }
        auto status=Status::applied;
        if (const auto* c=std::get_if<domain::CreateAccount>(&m.payload)) {
            if (!balances.emplace(c->account_id,0).second) status=Status::account_exists;
        } else {
            const auto& t=std::get<domain::Transfer>(m.payload);
            const auto from=balances.find(t.from),to=balances.find(t.to);
            if (from==balances.end() || to==balances.end()) status=Status::account_not_found;
            else if (from->second<t.amount) status=Status::insufficient_funds;
            else { from->second-=t.amount;to->second+=t.amount; }
        }
        receipts.emplace(m.request_id,domain::Receipt{m,status,++seq});
        domain::Amount sum=0;
        for (const auto& [id,balance]:balances) { (void)id;sum+=balance; }
        CHECK(sum==supply);
        return {status,seq,false,true};
    }
};

Sample response(std::size_t i,Operation op,domain::Status status,std::optional<domain::CommitSeq> sequence,
                bool replay,std::chrono::nanoseconds ns);

void generation() {
    const WorkloadConfig config{0x0123456789abcdefULL,12,100,150,5000,80};
    const auto w=generate(config),again=generate(config);
    CHECK(w.config==again.config && w.supply==again.supply && w.items==again.items);
    CHECK(w.items.size()==2*config.accounts+1+config.warmup_attempts+config.timed_attempts);
    CHECK(w.supply==1201);
    auto changed=config;changed.seed++;
    CHECK(trace_fingerprint(w)!=trace_fingerprint(generate(changed)));
    CHECK(domain::format_request_id(std::get<domain::Mutation>(w.items[0].command).request_id)=="0123456789abcdef0000000000000001");
    CHECK(domain::format_request_id(std::get<domain::Mutation>(w.items[1].command).request_id)=="0123456789abcdef0000000000000002");
    const auto start=2*config.accounts+1+config.warmup_attempts;
    CHECK(w.items[start].intent==Intent::sticky_reject);
    CHECK(w.items[start+1].predecessor==(Predecessor{start,Dependency::terminal}));
    CHECK(w.items[start+2].predecessor==(Predecessor{start+1,Dependency::applied}));
    std::set<domain::RequestId> ids;
    std::set<Intent> observed;
    std::vector<std::optional<domain::Decision>> decisions(w.items.size());
    Oracle oracle(w.supply);
    domain::Ledger actual(w.supply);
    LatencyCollector completed(config.timed_attempts);
    for (const auto& item:w.items) {
        CHECK(item.index<w.items.size() && &item==&w.items[item.index]);
        observed.insert(item.intent);
        CHECK(item.phase==(item.index<2*config.accounts+1?Phase::setup:
            item.index<start?Phase::warmup:Phase::timed));
        if (item.predecessor) {
            CHECK(item.predecessor->index<item.index && decisions[item.predecessor->index]);
            CHECK(domain::is_durable_outcome(decisions[item.predecessor->index]->status));
            if (item.predecessor->required==Dependency::applied)
                CHECK(decisions[item.predecessor->index]->status==domain::Status::applied);
        }
        if (const auto* m=std::get_if<domain::Mutation>(&item.command)) {
            CHECK(domain::valid_mutation(*m));
            const auto expected=oracle.submit(*m);
            const auto prepared=actual.prepare(*m);
            CHECK(expected==prepared.decision);
            if (expected.needs_record) { CHECK(ids.insert(m->request_id).second);actual.apply(prepared); }
            else CHECK(ids.contains(m->request_id));
            if (item.intent==Intent::repeat || item.intent==Intent::sticky_repeat) CHECK(expected.replayed);
            if (item.intent==Intent::conflict) CHECK(expected.status==domain::Status::id_conflict);
            if (item.intent==Intent::reject_missing) CHECK(expected.status==domain::Status::account_not_found);
            if (item.intent==Intent::reject_insufficient || item.intent==Intent::sticky_reject || item.intent==Intent::sticky_repeat)
                CHECK(expected.status==domain::Status::insufficient_funds);
            decisions[item.index]=expected;
            if (item.phase==Phase::timed) completed.record(response(item.index,operation_of(item.command),
                expected.status,expected.sequence,expected.replayed,1ns));
        } else if (const auto* account=std::get_if<transport::GetAccount>(&item.command)) {
            CHECK(actual.balance(account->account_id)==oracle.balances.at(account->account_id));
        } else if (const auto* outcome=std::get_if<transport::GetOutcome>(&item.command)) {
            CHECK(actual.outcome(outcome->request_id)==oracle.receipts.at(outcome->request_id));
        } else CHECK(actual.info().sequence==oracle.seq);
        if (!std::holds_alternative<domain::Mutation>(item.command) && item.phase==Phase::timed)
            completed.record(response(item.index,operation_of(item.command),domain::Status::ok,oracle.seq,false,1ns));
    }
    CHECK(completed.summarize_complete(w).attempts==config.timed_attempts);
    const auto invalidate=[&](Intent intent,auto change,bool timed_origin=false) {
        const TraceItem* item=nullptr;
        for (const auto& candidate:w.items) {
            if (candidate.phase==Phase::timed && candidate.intent==intent &&
                (!timed_origin || (candidate.predecessor && w.items[candidate.predecessor->index].phase==Phase::timed))) {
                item=&candidate;break;
            }
        }
        CHECK(item!=nullptr);
        LatencyCollector bad(config.timed_attempts);
        for (auto sample:completed.samples()) {
            if (sample.index==item->index) change(sample);
            bad.record(sample);
        }
        rejects([&]{(void)bad.summarize_complete(w);});
        std::ostringstream stream;
        rejects([&]{write_samples_csv(stream,w,bad);});
        CHECK(stream.str().empty());
    };
    invalidate(Intent::reject_missing,[](Sample& s){s.status=domain::Status::applied;});
    invalidate(Intent::reject_insufficient,[](Sample& s){s.status=domain::Status::applied;});
    invalidate(Intent::repeat,[](Sample& s){s.replayed=false;});
    invalidate(Intent::repeat,[](Sample& s){++*s.sequence;},true);
    invalidate(Intent::conflict,[](Sample& s){++*s.sequence;},true);
    invalidate(Intent::read_outcome,[](Sample& s){s.status=domain::Status::not_found;});
    invalidate(Intent::sticky_repeat,[](Sample& s){++*s.sequence;});
    invalidate(Intent::sticky_repeat,[](Sample& s){s.status=domain::Status::applied;});
    CHECK(observed.size()==13);
    CHECK(actual.info().sequence==oracle.seq);
    CHECK(actual.info().account_count==oracle.balances.size());
    for (const auto& [id,balance]:oracle.balances) CHECK(actual.balance(id)==balance);
    std::ostringstream csv;write_trace_csv(csv,w);
    CHECK(csv.str().starts_with("version,seed,accounts,funding,"));
    CHECK(trace_fingerprint(w)==16729921629421882031ULL);
    std::uint64_t independent_hash=14695981039346656037ULL;
    for (unsigned char c:csv.str()) independent_hash=(independent_hash^c)*1099511628211ULL;
    CHECK(independent_hash==trace_fingerprint(w));
    std::ostringstream again_csv;write_trace_csv(again_csv,again);
    CHECK(csv.str()==again_csv.str());
    auto minimal=generate({0,2,1,0,3,0});
    CHECK(minimal.supply==3 && minimal.items.size()==8);
    CHECK(domain::format_request_id(std::get<domain::Mutation>(minimal.items[0].command).request_id)=="00000000000000000000000000000001");
    for (auto bad : std::array<WorkloadConfig,7>{
          WorkloadConfig{0,1,1,0,3,0},WorkloadConfig{0,4097,1,0,3,0},
          WorkloadConfig{0,2,0,0,3,0},WorkloadConfig{0,2,domain::max_value,0,3,0},
          WorkloadConfig{0,2,1,max_attempts,3,0},WorkloadConfig{0,2,1,0,2,0},
          WorkloadConfig{0,2,1,0,3,101}}) rejects([&]{(void)generate(bad);});
    rejects([]{(void)generate({0,2,1,0,max_attempts,0});});
}
Sample response(std::size_t i,Operation op,domain::Status status,std::optional<domain::CommitSeq> sequence,
                bool replay,std::chrono::nanoseconds ns) {
    return {i,op,Disposition::response,status,sequence,replay,ns};
}
void samples() {
    using domain::Status;
    LatencyCollector empty(0);
    CHECK(empty.summarize().latency==Distribution{});
    rejects([&]{empty.record(response(0,Operation::transfer,Status::applied,1,false,0ns));});
    LatencyCollector single(1);
    single.record(response(0,Operation::transfer,Status::applied,1,false,42ns));
    CHECK(single.summarize().latency==(Distribution{42,42,42}));
    LatencyCollector a(20), b(20);
    a.record(response(0,Operation::transfer,Status::applied,1,false,1ns));
    a.record(response(2,Operation::create_account,Status::applied,2,false,3ns));
    a.record(response(4,Operation::transfer,Status::insufficient_funds,3,false,5ns));
    b.record(response(1,Operation::transfer,Status::applied,1,true,2ns));
    b.record(response(3,Operation::transfer,Status::insufficient_funds,3,true,4ns));
    b.record(response(5,Operation::transfer,Status::id_conflict,3,false,6ns));
    b.record(response(6,Operation::get_account,Status::ok,0,false,7ns));
    b.record(response(7,Operation::get_outcome,Status::not_found,3,false,8ns));
    b.record(response(8,Operation::transfer,Status::busy,std::nullopt,false,9ns));
    b.record({9,Operation::transfer,Disposition::ambiguous,std::nullopt,std::nullopt,false,10ns});
    b.record({10,Operation::transfer,Disposition::cancelled_no_effect,std::nullopt,std::nullopt,false,11ns});
    b.record({11,Operation::transfer,Disposition::blocked_dependency,std::nullopt,std::nullopt,false,12ns});
    a.merge(b);
    const auto s=a.summarize();
    CHECK(s.attempts==12 && s.responses==9 && s.fresh_terminal==3 && s.fresh_applied_transfer==1 &&
          s.fresh_applied_create==1 && s.fresh_rejected==1 && s.replayed_terminal==2 &&
          s.replayed_rejected==1 && s.conflicts==1 && s.read_ok==1 && s.read_missing==1 &&
          s.transient==1 && s.ambiguous==1 && s.cancelled_no_effect==1 && s.blocked_dependency==1);
    CHECK(s.latency==(Distribution{6,12,12}));
    rejects([&]{a.merge(b);});CHECK(a.samples().size()==12);
    rejects([&]{a.merge(a);});
    rejects([&]{a.record(response(0,Operation::transfer,Status::applied,1,false,1ns));});
    for (auto bad:std::array<Sample,8>{
        response(20,Operation::transfer,Status::applied,0,false,1ns),
        response(20,Operation::create_account,Status::insufficient_funds,1,false,1ns),
        response(20,Operation::transfer,Status::id_conflict,1,true,1ns),
        response(20,Operation::transfer,Status::busy,1,false,1ns),
        response(20,Operation::get_status,Status::not_found,1,false,1ns),
        response(20,Operation::get_account,Status::ok,1,true,1ns),
        response(20,Operation::get_account,Status::ok,1,false,-1ns),
        Sample{20,Operation::transfer,Disposition::ambiguous,Status::applied,1,false,1ns}})
        rejects([&]{a.record(bad);});
    LatencyCollector percentile(100);
    for (std::size_t i=0;i<100;++i)
        percentile.record({i,Operation::transfer,Disposition::ambiguous,std::nullopt,std::nullopt,false,
                           std::chrono::nanoseconds(static_cast<long long>(100-i))});
    CHECK(percentile.summarize().latency==(Distribution{50,95,99}));
    const auto now=std::chrono::steady_clock::now();
    CHECK(elapsed_ns(now,now)==0ns);
    CHECK(elapsed_ns(now,now+1ms)==1ms);
    rejects([&]{(void)elapsed_ns(now,now-1ms);});
    rejects([]{(void)elapsed_ns(std::chrono::steady_clock::time_point::min(),std::chrono::steady_clock::time_point::max());});
}
void exports() {
    using domain::Status;
    const auto w=generate({7,2,1,0,3,0});
    LatencyCollector good(3);
    good.record(response(7,Operation::transfer,Status::insufficient_funds,6,true,3ns));
    good.record(response(5,Operation::transfer,Status::insufficient_funds,6,false,1ns));
    rejects([&]{good.require_complete(w);});
    good.record(response(6,Operation::transfer,Status::applied,7,false,2ns));
    CHECK(good.summarize_complete(w).fresh_applied_transfer==1);
    LatencyCollector false_success(3);
    for (std::size_t i=5;i<8;++i)
        false_success.record(response(i,Operation::transfer,Status::applied,i+1,false,1ns));
    rejects([&]{(void)false_success.summarize_complete(w);});
    std::ostringstream fake_csv;
    rejects([&]{write_samples_csv(fake_csv,w,false_success);});
    CHECK(fake_csv.str().empty());
    LatencyCollector duplicate_seq(3);
    duplicate_seq.record(response(5,Operation::transfer,Status::insufficient_funds,6,false,1ns));
    duplicate_seq.record(response(6,Operation::transfer,Status::applied,6,false,2ns));
    duplicate_seq.record(response(7,Operation::transfer,Status::insufficient_funds,6,true,3ns));
    rejects([&]{(void)duplicate_seq.summarize_complete(w);});
    LatencyCollector reversed_dependency(3);
    reversed_dependency.record(response(5,Operation::transfer,Status::insufficient_funds,7,false,1ns));
    reversed_dependency.record(response(6,Operation::transfer,Status::applied,6,false,2ns));
    reversed_dependency.record(response(7,Operation::transfer,Status::insufficient_funds,7,true,3ns));
    rejects([&]{(void)reversed_dependency.summarize_complete(w);});
    // Independent timed commits may complete out of trace-index order and
    // unknown/unmeasured operations may leave sequence gaps.
    const auto wider=generate({7,2,1,0,5,0});
    LatencyCollector gaps(5);
    gaps.record(response(5,Operation::transfer,Status::insufficient_funds,9,false,1ns));
    gaps.record(response(6,Operation::transfer,Status::applied,12,false,2ns));
    gaps.record(response(7,Operation::transfer,Status::insufficient_funds,9,true,3ns));
    for(std::size_t i=8;i<10;++i)
        gaps.record({i,operation_of(wider.items[i].command),wider.items[i].predecessor ?
            Disposition::blocked_dependency : Disposition::ambiguous,std::nullopt,std::nullopt,false,4ns});
    gaps.require_complete(wider);
    // Find a deterministic small trace with two unrelated candidate
    // transfers that can both apply from initialized balances. Swapped
    // commit order is legal and must not be rejected by index ordering.
    bool reversed_ok=false;
    for (std::uint64_t seed=0;seed<100 && !reversed_ok;++seed) {
        const auto concurrent=generate({seed,2,100,0,5,0});
        if (concurrent.items[8].intent!=Intent::transfer_candidate ||
            concurrent.items[9].intent!=Intent::transfer_candidate) continue;
        const auto first=std::get<domain::Transfer>(std::get<domain::Mutation>(concurrent.items[8].command).payload);
        const auto second=std::get<domain::Transfer>(std::get<domain::Mutation>(concurrent.items[9].command).payload);
        if(first.from==second.from && first.amount+second.amount>100) continue;
        LatencyCollector disordered(5);
        disordered.record(response(5,Operation::transfer,Status::insufficient_funds,9,false,1ns));
        disordered.record(response(6,Operation::transfer,Status::applied,12,false,2ns));
        disordered.record(response(7,Operation::transfer,Status::insufficient_funds,9,true,3ns));
        disordered.record(response(8,Operation::transfer,Status::applied,20,false,4ns));
        disordered.record(response(9,Operation::transfer,Status::applied,19,false,5ns));
        CHECK(disordered.summarize_complete(concurrent).fresh_applied_transfer==3);
        reversed_ok=true;
    }
    CHECK(reversed_ok);
    std::ostringstream csv;write_samples_csv(csv,w,good);
    CHECK(csv.str()=="version,seed,phase,index,operation,disposition,status,commit_seq,observed_seq,replayed,duration_ns\n"
          "1,7,timed,5,transfer,response,INSUFFICIENT_FUNDS,6,,false,1\n"
          "1,7,timed,6,transfer,response,APPLIED,7,,false,2\n"
          "1,7,timed,7,transfer,response,INSUFFICIENT_FUNDS,6,,true,3\n");
    LatencyCollector wrong(3);
    wrong.record(response(5,Operation::get_status,Status::ok,5,false,0ns));
    wrong.record(response(6,Operation::transfer,Status::applied,7,false,1ns));
    wrong.record(response(7,Operation::transfer,Status::applied,7,true,2ns));
    rejects([&]{wrong.require_complete(w);});
    LatencyCollector blocked(3);
    blocked.record({5,Operation::transfer,Disposition::blocked_dependency,std::nullopt,std::nullopt,false,1ns});
    blocked.record({6,Operation::transfer,Disposition::blocked_dependency,std::nullopt,std::nullopt,false,2ns});
    blocked.record({7,Operation::transfer,Disposition::blocked_dependency,std::nullopt,std::nullopt,false,3ns});
    rejects([&]{blocked.require_complete(w);});
    LatencyCollector dependency(3);
    dependency.record({5,Operation::transfer,Disposition::ambiguous,std::nullopt,std::nullopt,false,1ns});
    dependency.record({6,Operation::transfer,Disposition::blocked_dependency,std::nullopt,std::nullopt,false,2ns});
    dependency.record({7,Operation::transfer,Disposition::blocked_dependency,std::nullopt,std::nullopt,false,3ns});
    dependency.require_complete(w);
    LatencyCollector leaked(3);
    leaked.record({5,Operation::transfer,Disposition::ambiguous,std::nullopt,std::nullopt,false,1ns});
    leaked.record(response(6,Operation::transfer,Status::applied,7,false,2ns));
    leaked.record(response(7,Operation::transfer,Status::applied,6,true,3ns));
    rejects([&]{leaked.require_complete(w);});
    RunMetadata m{"native\"test","v1","native flush","abc",std::nullopt,"linux","gcc","fs",1,2};
    std::ostringstream json;write_metadata_json(json,w,m);
    CHECK(json.str().find("native\\\"test")!=std::string::npos);
    CHECK(json.str().find("\"hardware\":null")!=std::string::npos);
    CHECK(json.str().find("\"seed\":\"7\"")!=std::string::npos);
    m.producers=0;rejects([&]{write_metadata_json(json,w,m);});
}
}
int main() { generation();samples();exports();std::cout << "benchmark utilities pass\n"; }
