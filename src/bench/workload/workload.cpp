#include <ledgerforge/bench/workload.hpp>
#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <string_view>

namespace ledgerforge::bench {
namespace {
class Random {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() noexcept {
        // SplitMix64; unsigned wraparound is intentional and specified.
        auto z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    std::uint64_t draw(std::uint64_t bound) {
        if (bound == 0) throw std::logic_error("zero random bound");
        const auto threshold = (std::uint64_t{0} - bound) % bound;
        for (;;) {
            const auto v = next();
            if (v >= threshold) return v % bound;
        }
    }
private:
    std::uint64_t state_;
};

domain::RequestId request_id(std::uint64_t seed, std::uint64_t ordinal) {
    domain::RequestId result{};
    for (unsigned i = 0; i != 8; ++i) {
        const auto shift = (7U-i)*8U;
        result[i] = static_cast<std::byte>((seed >> shift) & 0xffU);
        result[8+i] = static_cast<std::byte>((ordinal >> shift) & 0xffU);
    }
    return result;
}

std::string_view phase_name(Phase value) {
    switch (value) {
    case Phase::setup: return "setup";
    case Phase::warmup: return "warmup";
    case Phase::timed: return "timed";
    }
    throw std::invalid_argument("phase");
}
std::string_view intent_name(Intent value) {
    switch (value) {
    case Intent::setup_create: return "setup_create";
    case Intent::setup_fund: return "setup_fund";
    case Intent::transfer_candidate: return "transfer_candidate";
    case Intent::reject_missing: return "reject_missing";
    case Intent::reject_insufficient: return "reject_insufficient";
    case Intent::repeat: return "repeat";
    case Intent::conflict: return "conflict";
    case Intent::read_account: return "read_account";
    case Intent::read_outcome: return "read_outcome";
    case Intent::read_status: return "read_status";
    case Intent::sticky_reject: return "sticky_reject";
    case Intent::sticky_fund: return "sticky_fund";
    case Intent::sticky_repeat: return "sticky_repeat";
    }
    throw std::invalid_argument("intent");
}
std::string_view operation_name(Operation value) {
    switch (value) {
    case Operation::create_account: return "create_account";
    case Operation::transfer: return "transfer";
    case Operation::get_account: return "get_account";
    case Operation::get_outcome: return "get_outcome";
    case Operation::get_status: return "get_status";
    }
    throw std::invalid_argument("operation");
}
void write_checked(std::ostream& out, std::string_view text) {
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!out) throw std::ios_base::failure("trace output failed");
}
std::string fields(const TraceItem& item) {
    std::string id, account, from, to, amount;
    if (const auto* m = std::get_if<domain::Mutation>(&item.command)) {
        id = domain::format_request_id(m->request_id);
        if (const auto* c = std::get_if<domain::CreateAccount>(&m->payload)) {
            account = std::to_string(c->account_id);
        } else {
            const auto& t = std::get<domain::Transfer>(m->payload);
            from = std::to_string(t.from); to = std::to_string(t.to); amount = std::to_string(t.amount);
        }
    } else if (const auto* a = std::get_if<transport::GetAccount>(&item.command)) {
        account = std::to_string(a->account_id);
    } else if (const auto* o = std::get_if<transport::GetOutcome>(&item.command)) {
        id = domain::format_request_id(o->request_id);
    }
    return id+","+account+","+from+","+to+","+amount;
}
class FnvBuffer final : public std::streambuf {
public:
    std::uint64_t value = 14695981039346656037ULL;
protected:
    int_type overflow(int_type ch) override {
        if (!traits_type::eq_int_type(ch, traits_type::eof())) {
            value ^= static_cast<unsigned char>(traits_type::to_char_type(ch));
            value *= 1099511628211ULL;
        }
        return traits_type::not_eof(ch);
    }
    std::streamsize xsputn(const char* b, std::streamsize n) override {
        for (std::streamsize i=0; i<n; ++i) overflow(traits_type::to_int_type(b[i]));
        return n;
    }
};
} // namespace

Operation operation_of(const transport::Command& command) noexcept {
    if (const auto* m = std::get_if<domain::Mutation>(&command))
        return std::holds_alternative<domain::CreateAccount>(m->payload)
            ? Operation::create_account : Operation::transfer;
    if (std::holds_alternative<transport::GetAccount>(command)) return Operation::get_account;
    if (std::holds_alternative<transport::GetOutcome>(command)) return Operation::get_outcome;
    return Operation::get_status;
}

Workload generate(const WorkloadConfig& c) {
    if (c.accounts < 2 || c.accounts > 4096 || c.hotspot_percent > 100 ||
        c.initial_balance == 0 || c.initial_balance > (domain::max_value-1)/c.accounts ||
        c.timed_attempts < 3) throw std::invalid_argument("invalid workload configuration");
    const auto setup = 2*c.accounts+1;
    if (c.warmup_attempts > max_attempts-setup ||
        c.timed_attempts > max_attempts-setup-c.warmup_attempts)
        throw std::invalid_argument("workload attempt cap");
    const auto total = setup+c.warmup_attempts+c.timed_attempts;
    Workload result{c,c.accounts*c.initial_balance+1,{}};
    result.items.reserve(total);
    Random rng(c.seed);
    std::vector<std::size_t> originals;
    originals.reserve(c.warmup_attempts+c.timed_attempts);
    std::uint64_t ordinal=0;
    const auto add = [&](Phase phase, Intent intent, transport::Command command,
                         std::optional<Predecessor> dep = std::nullopt) {
        const auto index=result.items.size();
        result.items.push_back({index,phase,intent,std::move(command),dep});
        return index;
    };
    const auto fresh = [&](Phase phase, Intent intent, auto payload,
                           std::optional<Predecessor> dep = std::nullopt) {
        return add(phase,intent,domain::Mutation{request_id(c.seed,++ordinal),payload},dep);
    };
    for (domain::AccountId a=1; a<=c.accounts; ++a) {
        const auto index=fresh(Phase::setup,Intent::setup_create,domain::CreateAccount{a});
        fresh(Phase::setup,Intent::setup_fund,domain::Transfer{0,a,c.initial_balance},
              Predecessor{index,Dependency::applied});
    }
    const auto sticky=c.accounts+1;
    fresh(Phase::setup,Intent::setup_create,domain::CreateAccount{sticky});
    const auto normal = [&](Phase phase) {
        const auto draw=rng.draw(100);
        const auto hot=rng.draw(100)<c.hotspot_percent;
        const auto source=1+rng.draw(hot ? std::min<std::size_t>(c.accounts,4) : c.accounts);
        auto dest=1+rng.draw(c.accounts-1);
        if (dest>=source) ++dest;
        const auto amount=1+rng.draw(c.initial_balance);
        if (draw<50 || originals.empty()) {
            originals.push_back(fresh(phase,Intent::transfer_candidate,domain::Transfer{source,dest,amount}));
        } else if (draw<60) {
            originals.push_back(fresh(phase,Intent::reject_missing,domain::Transfer{source,c.accounts+2,amount}));
        } else if (draw<70) {
            originals.push_back(fresh(phase,Intent::reject_insufficient,domain::Transfer{source,dest,result.supply}));
        } else if (draw<85) {
            const auto index=originals[rng.draw(originals.size())];
            auto mutation=std::get<domain::Mutation>(result.items[index].command);
            if (draw<80) {
                add(phase,Intent::repeat,mutation,Predecessor{index,Dependency::terminal});
            } else {
                auto& transfer=std::get<domain::Transfer>(mutation.payload);
                transfer.amount=transfer.amount==domain::max_value ? transfer.amount-1 : transfer.amount+1;
                add(phase,Intent::conflict,mutation,Predecessor{index,Dependency::terminal});
            }
        } else if (draw<90) {
            add(phase,Intent::read_account,transport::GetAccount{source});
        } else if (draw<95) {
            const auto index=originals[rng.draw(originals.size())];
            const auto& mutation=std::get<domain::Mutation>(result.items[index].command);
            add(phase,Intent::read_outcome,transport::GetOutcome{mutation.request_id},
                Predecessor{index,Dependency::terminal});
        } else {
            add(phase,Intent::read_status,transport::GetStatus{});
        }
    };
    for (std::size_t i=0;i<c.warmup_attempts;++i) normal(Phase::warmup);
    const auto rejected=fresh(Phase::timed,Intent::sticky_reject,domain::Transfer{sticky,0,1});
    const auto funding=fresh(Phase::timed,Intent::sticky_fund,domain::Transfer{0,sticky,1},
                             Predecessor{rejected,Dependency::terminal});
    auto repeat=std::get<domain::Mutation>(result.items[rejected].command);
    add(Phase::timed,Intent::sticky_repeat,repeat,Predecessor{funding,Dependency::applied});
    for (std::size_t i=3;i<c.timed_attempts;++i) normal(Phase::timed);
    return result;
}

void write_trace_csv(std::ostream& out,const Workload& w) {
    write_checked(out,"version,seed,accounts,funding,warmup,timed,hotspot_percent,supply,index,phase,intent,operation,request_id,account,from,to,amount,predecessor,required\n");
    const auto& c=w.config;
    const auto prefix=std::to_string(trace_version)+","+std::to_string(c.seed)+","+std::to_string(c.accounts)+","+
        std::to_string(c.initial_balance)+","+std::to_string(c.warmup_attempts)+","+std::to_string(c.timed_attempts)+","+
        std::to_string(c.hotspot_percent)+","+std::to_string(w.supply)+",";
    for (const auto& item:w.items) {
        auto row=prefix+std::to_string(item.index)+","+std::string(phase_name(item.phase))+","+
            std::string(intent_name(item.intent))+","+std::string(operation_name(operation_of(item.command)))+","+fields(item)+",";
        if (item.predecessor) {
            row+=std::to_string(item.predecessor->index)+","+
                (item.predecessor->required==Dependency::applied ? "applied" : "terminal");
        } else row+=",";
        row+="\n";
        write_checked(out,row);
    }
}
std::uint64_t trace_fingerprint(const Workload& w) {
    FnvBuffer buf;
    std::ostream out(&buf);
    write_trace_csv(out,w);
    return buf.value;
}
} // namespace ledgerforge::bench
