#include "baseline.hpp"
#include <ledgerforge/bench/workload.hpp>
#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ledgerforge;
using bench::sqlite::Baseline;
using bench::sqlite::Limits;
using bench::sqlite::State;
using domain::Status;
namespace fs=std::filesystem;
namespace {
#define CHECK(...) do { if(!(__VA_ARGS__)) {std::cerr<<__FILE__<<':'<<__LINE__<<": " #__VA_ARGS__<<'\n';std::exit(1);} } while(false)

template<class F> void rejects(F&& f) {
    bool thrown=false;try { f(); } catch(const std::exception&) { thrown=true; } CHECK(thrown);
}
class Root {
public:
    Root() {
        const auto token=std::chrono::steady_clock::now().time_since_epoch().count();
        for(int i=0;i<100;++i) {
            path=fs::temp_directory_path()/("ledgerforge-sqlite-test-"+std::to_string(token)+"-"+std::to_string(i));
            if(fs::create_directory(path)) return;
        }
        throw std::runtime_error("temp root");
    }
    ~Root(){std::error_code ec;fs::remove_all(path,ec);}
    fs::path path;
};
domain::RequestId rid(unsigned key) {
    domain::RequestId id{};id[14]=static_cast<std::byte>((key>>8)&255);id[15]=static_cast<std::byte>(key&255);return id;
}
domain::Mutation create(unsigned key,domain::AccountId account) {return {rid(key),domain::CreateAccount{account}};}
domain::Mutation transfer(unsigned key,domain::AccountId from,domain::AccountId to,domain::Amount amount) {
    return {rid(key),domain::Transfer{from,to,amount}};
}
domain::Decision submit(Baseline& b,const domain::Mutation& m) {
    const auto r=b.submit_batch(std::span<const domain::Mutation>(&m,1));CHECK(r.size()==1);return r[0];
}
void runtime(Baseline& b) {
    const auto& r=b.runtime_info();CHECK(r.version=="3.55.0" && r.source_id==
        "2026-12-07 14:18:39 c63252be05c68d554991a6c822b67595ea358916c16f2c27d1c611000e56a985");
    CHECK(!r.vfs.empty() && r.journal_mode=="wal" && r.synchronous==2 && r.wal_autocheckpoint==0);
    CHECK(std::find(r.compile_options.begin(),r.compile_options.end(),"THREADSAFE=1")!=r.compile_options.end());
    CHECK(std::find(r.compile_options.begin(),r.compile_options.end(),"OMIT_LOAD_EXTENSION")!=r.compile_options.end());
    CHECK(std::find(r.compile_options.begin(),r.compile_options.end(),"NO_SYNC")==r.compile_options.end());
}
void compare_group(Baseline& b,domain::Ledger& ref,std::span<const domain::Mutation> group) {
    std::vector<domain::Decision> expected;expected.reserve(group.size());
    for(const auto& m:group) {
        const auto p=ref.prepare(m);
        if(p.decision.needs_record) ref.apply(p);
        auto d=p.decision;d.needs_record=false;expected.push_back(d);
    }
    CHECK(b.submit_batch(group)==expected);
    CHECK(b.get_status()==ref.info());
}
void compare_receipt(Baseline& b,const domain::Ledger& ref,const domain::RequestId& id) {
    const auto got=b.get_outcome(id);
    CHECK(got.request_id==id && got.observed_seq==ref.info().sequence && got.receipt==ref.outcome(id));
}
void compare_account(Baseline& b,const domain::Ledger& ref,domain::AccountId id) {
    const auto got=b.get_account(id);
    CHECK(got.account_id==id && got.observed_seq==ref.info().sequence && got.balance==ref.balance(id));
}
void history(const fs::path& path) {
    const auto trace=bench::generate({0x123456789abcdef0ULL,12,100,24,500,80});
    auto init=Baseline::initialize(path,trace.supply,Limits{{},8});
    CHECK(init.ledger->state()==State::ready);runtime(*init.ledger);
    domain::Ledger ref(trace.supply);
    std::vector<domain::Mutation> group;
    std::vector<domain::RequestId> ids;
    const auto flush=[&] {
        if(!group.empty()) { compare_group(*init.ledger,ref,group);group.clear(); }
    };
    for(const auto& item:trace.items) {
        if(const auto* m=std::get_if<domain::Mutation>(&item.command)) {
            group.push_back(*m);ids.push_back(m->request_id);
            if(group.size()==8) flush();
        } else {
            flush();
            if(const auto* a=std::get_if<transport::GetAccount>(&item.command)) compare_account(*init.ledger,ref,a->account_id);
            else if(const auto* o=std::get_if<transport::GetOutcome>(&item.command)) compare_receipt(*init.ledger,ref,o->request_id);
            else CHECK(init.ledger->get_status()==ref.info());
        }
    }
    flush();
    for(domain::AccountId id=0;id<=14;++id) compare_account(*init.ledger,ref,id);
    for(const auto& id:ids) compare_receipt(*init.ledger,ref,id);
    rejects([&]{(void)Baseline::open_existing(path);});
    init.ledger->close();init.ledger->close();
    CHECK(init.ledger->state()==State::closed);
    rejects([&]{(void)init.ledger->get_status();});
    auto open=Baseline::open_existing(path,Limits{{},8});
    runtime(*open.ledger);CHECK(open.ledger->get_status()==ref.info());
    for(domain::AccountId id=0;id<=14;++id) compare_account(*open.ledger,ref,id);
    for(const auto& id:ids) compare_receipt(*open.ledger,ref,id);
    // Actual old IDs replay without mutation or sequence changes.
    const std::array old{std::get<domain::Mutation>(trace.items[0].command),
        std::get<domain::Mutation>(trace.items[1].command)};
    compare_group(*open.ledger,ref,old);
    open.ledger->close();
}
void caps(const fs::path& path) {
    const Limits limits{{2,4},8};
    auto init=Baseline::initialize(path,100,limits);
    auto& b=*init.ledger;
    domain::Ledger ref(100,limits.domain_limits);
    const auto rejected=transfer(4,1,0,1);
    const std::array group{create(1,1),create(2,2),create(3,1),create(1,0),rejected,
        transfer(5,0,1,5),rejected,transfer(3,0,1,1)};
    compare_group(b,ref,group);
    CHECK(b.get_outcome(rid(2)).receipt==std::nullopt);
    CHECK(b.get_outcome(rid(3)).receipt->status==Status::account_exists);
    CHECK(b.get_outcome(rid(4)).receipt->status==Status::insufficient_funds);
    CHECK(b.get_status().sequence==4 && b.get_account(1).balance==5);
    CHECK(submit(b,rejected)==(domain::Decision{Status::insufficient_funds,3,true,false}));
    CHECK(submit(b,transfer(9,0,1,1)).status==Status::capacity);
    CHECK(submit(b,create(1,0)).status==Status::invalid_request);
    rejects([&]{(void)b.submit_batch({});});
    std::array<domain::Mutation,9> too_many{};rejects([&]{(void)b.submit_batch(too_many);});
    b.close();
    rejects([&]{(void)Baseline::open_existing(path,Limits{{2,3},8});});
    auto reopened=Baseline::open_existing(path,limits);
    CHECK(reopened.ledger->get_status()==ref.info());
}
void maximum(const fs::path& path) {
    auto init=Baseline::initialize(path,domain::max_value);
    domain::Ledger ref(domain::max_value);
    const std::array group{create(1,1),transfer(2,0,1,domain::max_value),
        transfer(3,1,0,domain::max_value)};
    compare_group(*init.ledger,ref,group);
    CHECK(init.ledger->get_account(0).balance==domain::max_value);
    init.ledger->close();
    auto open=Baseline::open_existing(path);
    CHECK(open.ledger->get_status()==ref.info());
}
void tamper(const fs::path& path,const char* sql) {
    sqlite3* db=nullptr;
    auto u=(path/"ledger.sqlite3").u8string();
    auto native=std::string(reinterpret_cast<const char*>(u.data()),u.size());
    CHECK(sqlite3_open_v2(native.c_str(),&db,SQLITE_OPEN_READWRITE,nullptr)==SQLITE_OK);
    CHECK(sqlite3_exec(db,sql,nullptr,nullptr,nullptr)==SQLITE_OK);
    CHECK(sqlite3_close(db)==SQLITE_OK);
}
void corruption(const fs::path& path) {
    auto init=Baseline::initialize(path,100);
    const std::array group{create(1,1),transfer(2,0,1,5)};
    CHECK(init.ledger->submit_batch(group)[1].status==Status::applied);
    init.ledger->close();
    // Structurally valid under STRICT and CHECK/index constraints, but
    // impossible according to the ordered semantic receipt history.
    tamper(path,"UPDATE receipts SET outcome=3 WHERE seq=2");
    rejects([&]{(void)Baseline::open_existing(path);});
    CHECK(fs::is_regular_file(path/"ledger.sqlite3"));
}
void sql_failure(const fs::path& path) {
    auto init=Baseline::initialize(path,100);
    CHECK(submit(*init.ledger,create(1,1)).status==Status::applied);
    // Deliberate external sabotage solely to exercise failure after a
    // staged statement. Direct parallel external edits are NOT supported.
    tamper(path,"CREATE TRIGGER fail_second BEFORE INSERT ON receipts WHEN NEW.seq=3 BEGIN SELECT RAISE(ABORT,'fixture'); END");
    const std::array group{transfer(2,0,1,5),transfer(3,0,1,6)};
    rejects([&]{(void)init.ledger->submit_batch(group);});
    CHECK(init.ledger->state()==State::poisoned);
    rejects([&]{(void)init.ledger->get_status();});
    rejects([&]{(void)init.ledger->get_account(0);});
    rejects([&]{(void)init.ledger->get_outcome(rid(2));});
    rejects([&]{(void)submit(*init.ledger,group[0]);});
    // Finalize may report the prior SQL statement error again. Explicit
    // close still releases resources and the lock before propagating it.
    try { init.ledger->close(); } catch(const std::runtime_error&) {}
    CHECK(init.ledger->state()==State::closed);
    init.ledger->close();
    tamper(path,"DROP TRIGGER fail_second");
    auto reopened=Baseline::open_existing(path);
    CHECK(reopened.ledger->get_status().sequence==1);
    CHECK(reopened.ledger->get_account(1).balance==0);
    CHECK(!reopened.ledger->get_outcome(rid(2)).receipt);
    CHECK(submit(*reopened.ledger,group[0]).status==Status::applied);
}
void initialization(const fs::path& root) {
    const auto path=root/"absent";
    rejects([&]{(void)Baseline::open_existing(path);});
    rejects([&]{(void)Baseline::initialize(path,0);});
    rejects([&]{(void)Baseline::initialize(path,domain::max_value+1);});
    rejects([&]{(void)Baseline::initialize(path,100,Limits{{0,1},1});});
    rejects([&]{(void)Baseline::initialize(path,100,Limits{{1,1},65});});
    CHECK(!fs::exists(path));
    fs::create_directory(path);rejects([&]{(void)Baseline::initialize(path,100);});
    rejects([&]{(void)Baseline::open_existing(path);});
    CHECK(!fs::exists(path/"ledger.sqlite3"));
    auto init=Baseline::initialize(root/"schema",100);init.ledger->close();
    tamper(root/"schema","CREATE TABLE foreign_table(x INTEGER)");
    rejects([&]{(void)Baseline::open_existing(root/"schema");});
    auto other=Baseline::initialize(root/"symlink",100);other.ledger->close();
    std::error_code ec;
    fs::create_symlink(root/"symlink"/"ledger.sqlite3",root/"symlink"/"ledger.sqlite3-wal",ec);
    if(!ec) rejects([&]{(void)Baseline::open_existing(root/"symlink");});
}
}
int main() {
    Root root;
    history(root.path/"history");caps(root.path/"caps");maximum(root.path/"maximum");
    corruption(root.path/"corrupt");sql_failure(root.path/"failure");initialization(root.path);
    std::cout<<"SQLite 3.55.0 baseline parity pass\n";
}
