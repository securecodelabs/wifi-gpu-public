#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "platform.hpp"
#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#else
#include <csignal>
#endif
#include "recovery.hpp"
#include "recovery_config.hpp"
#include "checkpoint.hpp"
#include "preview.hpp"
#include "cpu.hpp"
#include "hc22000.hpp"
#include "candidates.hpp"
#include "progress.hpp"
#include "hardware.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace wifi {
namespace {
using Clock=std::chrono::steady_clock;
std::atomic<bool> cancelled{false};
#ifdef _WIN32
BOOL WINAPI control(DWORD event) {
    if(event==CTRL_C_EVENT || event==CTRL_BREAK_EVENT) { cancelled=true; return TRUE; }
    return FALSE;
}
struct Control {
    Control() {
        cancelled=false;
        // Some launchers inherit the process attribute that ignores Ctrl+C.
        // Clear it for this process before installing our checkpointing handler.
        if(!SetConsoleCtrlHandler(nullptr,FALSE) || !SetConsoleCtrlHandler(control,TRUE))
            throw std::runtime_error("Cannot install Ctrl+C handler");
    }
    ~Control() { SetConsoleCtrlHandler(control,FALSE); }
};
#else
static_assert(std::atomic<bool>::is_always_lock_free,"Signal handler requires lock-free cancellation");
void control(int) { cancelled.store(true,std::memory_order_relaxed); }
struct Control {
    struct sigaction previous_int{},previous_term{};
    Control() {
        cancelled=false;
        struct sigaction action{}; action.sa_handler=control; sigemptyset(&action.sa_mask);
        if(sigaction(SIGINT,&action,&previous_int)<0) throw std::runtime_error("Cannot install SIGINT handler");
        if(sigaction(SIGTERM,&action,&previous_term)<0) {
            sigaction(SIGINT,&previous_int,nullptr);
            throw std::runtime_error("Cannot install SIGTERM handler");
        }
    }
    ~Control() { sigaction(SIGINT,&previous_int,nullptr); sigaction(SIGTERM,&previous_term,nullptr); }
};
#endif
std::string kernel_source(const std::string& override_path,Backend backend) {
    std::filesystem::path path;
    if(!override_path.empty()) path=absolute_path(override_path);
    else {
        path=executable_directory()/"kernels"/(backend==Backend::Vulkan ? "pbkdf2.spv" : "pbkdf2.cl");
    }
    Input file(path); return file.contents(1024*1024);
}
std::string result_json(const std::string& identity,const std::string& status,std::uint64_t next,const Matches& matches,const std::vector<Record>& records,const Progress& progress,const std::string& hardware,const std::string& latest,std::uint64_t tested,std::optional<std::uint64_t> total) {
    std::string json="{\"schema\":2,\"job_id\":"+json_string(identity)+",\"version\":"+json_string(WIFI_GPU_VERSION)+",\"status\":"+json_string(status)+",\"next_candidate\":"+json_string(std::to_string(next))+",\"total_records\":"+std::to_string(records.size())+",\"recovered\":"+std::to_string(matches.size())+",\"matches\":[";
    bool first=true;
    for(const auto& record:records) {
        auto hit=matches.find(record.id); if(hit==matches.end()) continue;
        if(!first) json+=',';
        first=false;
        json+="{\"record_id\":"+json_string(record.id)+",\"line\":"+std::to_string(record.line)+",\"type\":"+std::to_string(record.type)+",\"ssid_hex\":"+json_string(hex_bytes(record.ssid))+",\"ssid_display\":"+json_string(display(record.ssid))+",\"bssid\":"+json_string(hex_bytes(record.ap))+",\"client\":"+json_string(hex_bytes(record.client))+",\"password_hex\":"+json_string(hex_bytes(hit->second))+",\"password_display\":"+json_string(display(hit->second))+",\"verified\":true,\"hash\":"+json_string(record.original)+"}";
    }
    return json+"],\"telemetry\":"+progress_json(progress)+",\"hardware\":"+hardware+",\"latest_candidate_hex\":"+(latest.empty()?"null":json_string(latest))+",\"tested_candidates\":"+json_string(std::to_string(tested))+",\"total_candidates\":"+(total?json_string(std::to_string(*total)):"null")+"}\n";
}
bool same_path(const std::filesystem::path& a,const std::filesystem::path& b) {
    if(std::filesystem::exists(a) && std::filesystem::exists(b) && std::filesystem::equivalent(a,b)) return true;
#ifdef _WIN32
    auto x=std::filesystem::weakly_canonical(a).wstring(),y=std::filesystem::weakly_canonical(b).wstring();
    return CompareStringOrdinal(x.c_str(),static_cast<int>(x.size()),y.c_str(),static_cast<int>(y.size()),TRUE)==CSTR_EQUAL;
#else
    return std::filesystem::weakly_canonical(a)==std::filesystem::weakly_canonical(b);
#endif
}
// Owns one worker and its exception result. Destruction always joins, while
// wait() also propagates failures to the recovery/checkpoint error path.
class BackgroundTask {
public:
    BackgroundTask()=default;
    BackgroundTask(const BackgroundTask&)=delete;
    BackgroundTask& operator=(const BackgroundTask&)=delete;
    ~BackgroundTask() { if(worker.joinable()) worker.join(); }
    bool valid() const { return result.valid(); }
    void wait() {
        if(worker.joinable()) worker.join();
        if(result.valid()) result.get();
    }
    template<class Work> void start(Work&& work) {
        wait();
        std::packaged_task<void()> task(std::forward<Work>(work));
        auto next=task.get_future();
        worker=std::thread(std::move(task));
        result=std::move(next);
    }
private:
    std::thread worker;
    std::future<void> result;
};

class RecoveryError final:public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class CheckpointError final:public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct CandidateBatch {
    std::vector<Bytes> passwords;
    std::uint64_t end=0;
    std::uint64_t rejected=0;
    bool eof=false;
};

// Only this producer advances the candidate cursor. Consumers commit batch.end
// after verification, never the speculative position of the prefetched batch.
class CandidatePipeline {
public:
    CandidatePipeline(const Config& config,Candidates& source,std::uint64_t begin,bool overlap)
        : c(config),candidates(source),start(begin),prefetch(overlap) {
        for(auto& batch:batches) batch.passwords.reserve(c.batch);
    }
    CandidatePipeline(const CandidatePipeline&)=delete;
    CandidatePipeline& operator=(const CandidatePipeline&)=delete;
    const CandidateBatch& next() {
        if(pending.valid()) pending.wait(); else prepare(batches[current]);
        return batches[current];
    }
    bool exhausted(const CandidateBatch& batch) const {
        return batch.eof || batch.end==candidates.keyspace();
    }
    void prepare_next(bool eof) {
        if(!prefetch || eof || (c.limit && batches[current].end-start>=c.limit)) return;
        auto* next=&batches[current^1];
        pending.start([this,next] { prepare(*next); });
    }
    void advance() { if(prefetch) current^=1; }
private:
    void prepare(CandidateBatch& batch) {
        auto& passwords=batch.passwords;
        batch.rejected=0; batch.eof=false;
        std::size_t count=0;
        const auto before=candidates.position();
        while(count<c.batch && candidates.position()-before<std::max<std::size_t>(65536,c.batch) && (!c.limit || candidates.position()-start<c.limit) && !cancelled) {
            if(count==passwords.size()) passwords.emplace_back();
            auto& next=passwords[count];
            if(!candidates.next(next)) { batch.eof=true; break; }
            if(next.size()<8 || next.size()>63) { ++batch.rejected; continue; }
            ++count;
        }
        passwords.resize(count); batch.end=candidates.position();
    }
    const Config& c;
    Candidates& candidates;
    const std::uint64_t start;
    const bool prefetch;
    std::size_t current=0;
    std::array<CandidateBatch,2> batches;
    // Declared last: destruction joins the producer before its buffers die.
    BackgroundTask pending;
};

Candidates::Scan source_scan(const Config& c) {
    if(c.progress_json) std::cout<<R"json({"schema":2,"event":"progress","stage":"loading_sources","batch_size":)json"<<c.batch
        <<R"json(,"latest_candidate_hex":null})json"<<'\n'<<std::flush;
    std::cerr<<"Loading candidate sources and hashing inputs for session identity...\n";
    return [&c](std::uint64_t scanned,std::uint64_t total,double elapsed) {
        if(cancelled) throw std::runtime_error("Candidate initialization interrupted");
        if(!c.progress_json) return;
        std::cout<<R"json({"schema":2,"event":"progress","stage":"loading_sources","batch_size":)json"<<c.batch
            <<R"json(,"latest_candidate_hex":null,"wordlist_scan":{"bytes_scanned":)json"<<json_string(std::to_string(scanned))
            <<R"json(,"total_bytes":)json"<<json_string(std::to_string(total))<<R"json(,"elapsed_seconds":)json"<<elapsed
            <<R"json(,"cpu_threads":1}})json"<<'\n'<<std::flush;
    };
}

void validate_output_paths(const Config& c,const std::vector<std::filesystem::path>& inputs) {
    std::vector<std::filesystem::path> outputs;
    for(const auto& name:{c.output,c.session}) {
        if(name.empty()) continue;
        auto path=absolute_path(name); auto lock=path; lock+=".lock";
        for(const auto& input:inputs)
            if(same_path(path,input) || same_path(lock,input)) throw std::invalid_argument("Output/session would overwrite an input file");
        for(const auto& output:outputs)
            if(same_path(path,output) || same_path(lock,output)) throw std::invalid_argument("Output and session paths overlap");
        outputs.push_back(path); outputs.push_back(lock);
    }
}

struct BatchVerification {
    bool complete=true;
    std::optional<std::size_t> tested;
    std::optional<std::size_t> furthest_tested;
    void mark_tested(std::size_t index) {
        tested=index;
        furthest_tested=std::max(furthest_tested.value_or(0),index);
    }
};

bool exact_wpa2(const Record& record) {
    return record.type==2 && record.key_version==2 && record.contexts.size()==1;
}

void workload_defaults(Config& c,const std::vector<Record>& records) {
    // Large HIP batches suit the single-record GPU filter. Mixed verification
    // needs smaller work boundaries for progress, budgets and cancellation.
    if(c.cpu || c.backend!=Backend::Hip || c.batch_explicit) return;
    const bool fast=records.size()==1 && exact_wpa2(records.front()) && c.kernel.empty();
    c.batch=fast?262144:4096;
}

struct RecoveryProgress {
    std::uint64_t committed=0,initial=0,previous_tested=0;
    std::uint64_t start=0;
    std::uint64_t valid_start=0;
    std::uint64_t run_started_at_ms=0;
    std::uint64_t rejected=0;
    std::uint64_t valid=0;
    std::uint64_t derivations=0;
    std::uint64_t tested_count=0;
    std::optional<std::uint64_t> valid_total;
    std::optional<Clock::time_point> started;
    Clock::time_point reported{};
};

class RecoveryRun {
public:
    RecoveryRun(const Config& config,const std::vector<Record>& input,Input* hashes,const std::string& stdin_hash)
        : c(config),records(input),candidates(c.candidates,source_scan(c)) {
        progress.committed=c.skip; progress.initial=c.skip;
        auto paths=candidates.input_paths();
        if(hashes) paths.push_back(hashes->path);
        validate_output_paths(c,paths);
        std::string configuration="wifi-gpu-search-v2\n"+(hashes?hashes->sha256():stdin_hash)+"\n"+candidates.identity()+"\nnonce="+(c.corrections.has_value()?std::to_string(*c.corrections):"auto")+"\n";
        if(!c.kernel.empty()) { Input kernel(absolute_path(c.kernel)); configuration+="kernel="+kernel.sha256()+"\n"; }
        identity=hex_bytes(digest(Algorithm::Sha256,bytes(configuration)));
        restore_session();
        open_output();
        activity("restoring_position");
        candidates.seek(progress.initial);
        progress.valid_total=candidates.valid_total()-candidates.valid_position();
        candidates.seek(progress.committed);
        progress.start=progress.committed;
        progress.valid_start=candidates.valid_position();
        if(progress.previous_tested>*progress.valid_total) throw std::invalid_argument("Checkpoint tested count exceeds search size");
        progress.run_started_at_ms=static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        for(std::size_t i=0;i<records.size();++i) groups[records[i].ssid].push_back(i);
    }
    int run(std::size_t duplicates) {
        report_inputs(duplicates);
        if(matches.size()==records.size()) {
            save("recovered"); terminal("recovered");
            std::cerr<<"All records already verified in the session.\n";
            return 0;
        }
        initialize_device();
        progress.started=Clock::now(); progress.reported=*progress.started;
        save("running");
        activity("recovering");
        CandidatePipeline pipeline(c,candidates,progress.start,gpu!=nullptr);
        try {
            run_batches(pipeline);
            save(status); report(); terminal(status);
        } catch(...) {
            save_error();
            throw;
        }
        return exit_code();
    }
private:
    using Group=std::pair<const Bytes,std::vector<std::size_t>>;
    void terminal(const std::string& state) const {
        if(c.progress_json) std::cout<<"{\"schema\":2,\"event\":\"complete\",\"status\":"<<json_string(state)
            <<",\"snapshot\":"<<snapshot_json()<<"}\n"<<std::flush;
    }
    Progress telemetry() const {
        auto result=search_progress(progress.committed,progress.start,progress.valid,elapsed(),c.limit,c.runtime,candidates.keyspace(),
            progress.run_started_at_ms,progress.valid_total,progress.previous_tested+progress.tested_count);
        result.derivations_per_second=elapsed()>0?static_cast<double>(progress.derivations)/elapsed():0;
        return result;
    }
    std::string snapshot_json() const {
        return "{\"status\":"+json_string(status)+",\"next_candidate\":"+json_string(std::to_string(progress.committed))+
            ",\"tested_candidates\":"+json_string(std::to_string(progress.previous_tested+progress.tested_count))+
            ",\"total_candidates\":"+(progress.valid_total?json_string(std::to_string(*progress.valid_total)):"null")+
            ",\"recovered\":"+std::to_string(matches.size())+",\"total_records\":"+std::to_string(records.size())+
            ",\"telemetry\":"+progress_json(telemetry())+",\"hardware\":"+hardware+
            ",\"execution\":"+execution_json(c)+"}";
    }
    void activity(const std::string& stage) const {
        if(c.progress_json) std::cout<<R"json({"schema":2,"event":"progress","stage":)json"<<json_string(stage)
            <<R"json(,"batch_size":)json"<<c.batch<<R"json(,"latest_candidate_hex":)json"<<(latest.empty()?"null":json_string(latest))
            <<",\"snapshot\":"<<snapshot_json()<<"}\n"<<std::flush;
    }
    void restore_session() {
        if(c.session.empty()) return;
        auto path=absolute_path(c.session);
        // Acquire the sidecar lock before reading state, preventing stale resumes.
        session=std::make_unique<Snapshot>(path,c.resume || c.overwrite);
        if(c.resume) {
            Input saved(path); auto cursor=read_checkpoint(saved.contents(32*1024*1024),identity,matches,records);
            progress.initial=cursor.initial; progress.committed=cursor.next; progress.previous_tested=cursor.tested;
        }
    }
    void open_output() {
        if(c.output.empty()) return;
        auto path=absolute_path(c.output);
        output=std::make_unique<Snapshot>(path,c.overwrite || c.resume);
        if(!c.resume || !std::filesystem::exists(path)) return;
        Input saved(path); Bytes prefix; bool large=false;
        saved.line(prefix,200,large);
        auto expected=R"json({"schema":2,"job_id":)json"+json_string(identity)+",";
        std::string value(prefix.begin(),prefix.end());
        if(value.rfind(expected,0)!=0) throw std::invalid_argument("Existing output belongs to a different job; choose another --results-file path");
    }
    double elapsed() const {
        return progress.started?std::chrono::duration<double>(Clock::now()-*progress.started).count():0.0;
    }
    std::string output_text(const std::string& state) const {
        const auto tested=progress.previous_tested+progress.tested_count;
        auto result=result_json(identity,state,progress.committed,matches,records,telemetry(),hardware,latest,tested,progress.valid_total);
        result.resize(result.size()-2);
        return result+",\"execution\":"+execution_json(c)+"}\n";
    }
    void save(const std::string& state,bool asynchronous=false) try {
        // One immutable verified snapshot at a time. Join before another write
        // or a terminal checkpoint; the writer never reads live recovery state.
        if(checkpoint.valid()) checkpoint.wait();
        auto session_data=session?checkpoint_text(identity,{progress.initial,progress.committed,progress.previous_tested+progress.tested_count},matches):std::string{};
        auto output_data=output?output_text(state):std::string{};
        auto write=[s=session.get(),o=output.get(),
                    session_data=std::move(session_data),output_data=std::move(output_data)] {
            if(s) s->write(session_data);
            if(o) o->write(output_data);
        };
        if(asynchronous && (session || output)) checkpoint.start(std::move(write));
        else write();
    } catch(const std::bad_alloc&) {
        throw;
    } catch(const std::exception& e) {
        // Normalize serialization, worker and filesystem failures at the
        // checkpoint boundary, preserving their original diagnostic text.
        throw CheckpointError(e.what());
    }
    void save_error() {
        // Failed/interrupted batches replay on resume; independently verified
        // hits survive, but speculative candidate offsets never become durable.
        try { save("error"); }
        catch(const CheckpointError& e) { std::cerr<<"Could not save recovery state: "<<e.what()<<'\n'; }
        catch(const std::bad_alloc&) { std::cerr<<"Not enough memory to save recovery state\n"; }
    }
    void report_inputs(std::size_t duplicates) const {
        std::cerr<<"records="<<records.size()<<" duplicates="<<duplicates<<" SSIDs="<<groups.size()<<" start="<<progress.committed;
        std::cerr<<" keyspace="<<candidates.keyspace();
        std::cerr<<" backend="<<(c.cpu?std::string("CPU ")+cpu_provider():std::string(backend_name(c.backend))+" PBKDF2 + CPU MIC/PMKID verification")<<'\n';
    }
    void initialize_device() {
        activity("initializing_device");
        if(c.cpu) {
            cpu=std::make_unique<Cpu>(c.threads);
            hardware=cpu_hardware_json(cpu->threads());
            std::cerr<<"CPU threads="<<cpu->threads()<<"; GPU runtimes disabled\n";
            return;
        }
        gpu=std::make_unique<Gpu>(c.device,kernel_source(c.kernel,c.backend),c.backend,c.allow_software);
        if(auto test=gpu->derive({bytes("password")},bytes("IEEE"),4096,c.chunk,c.group);
           test.pmks[0]!=reference(bytes("password"),bytes("IEEE"),4096)) throw RecoveryError("GPU startup self-test failed");
        if(gpu->info().software) std::cerr<<"SOFTWARE VULKAN: CPU execution; not GPU acceleration\n";
        hardware=gpu_hardware_json(c.backend,c.device,gpu->info());
        std::cerr<<"GPU="<<gpu->info().name<<"; startup self-test passed\n";
    }
    void report() const {
        auto seconds=elapsed();
        std::cerr<<"status="<<status<<" next="<<progress.committed<<" candidates="<<progress.valid<<" rejected="<<progress.rejected
            <<" recovered="<<matches.size()<<'/'<<records.size()<<" derivations="<<progress.derivations
            <<" elapsed_s="<<seconds<<" derivations_per_second="<<(seconds>0?static_cast<double>(progress.derivations)/seconds:0)<<'\n';
    }
    void report_if_due() {
        if(std::chrono::duration<double>(Clock::now()-progress.reported).count()<c.status_every) return;
        report(); progress.reported=Clock::now();
    }
    void report_filter() {
        if(filter_reported) return;
        std::cerr<<"GPU WPA2 EAPOL MIC filter enabled; hits independently CPU verified\n";
        filter_reported=true;
    }
    bool stop_requested() {
        if(cancelled) { status="interrupted"; return true; }
        if(c.runtime && elapsed()>=c.runtime) { status="runtime_limit"; return true; }
        if(c.limit && progress.committed-progress.start>=c.limit) { status="candidate_limit"; return true; }
        return false;
    }
    void run_batches(CandidatePipeline& pipeline) {
        while(matches.size()<records.size()) {
            if(stop_requested()) return;
            const auto& batch=pipeline.next();
            progress.rejected+=batch.rejected;
            if(cancelled) { status="interrupted"; return; }
            const bool eof=pipeline.exhausted(batch);
            pipeline.prepare_next(eof);
            auto verification=verify_batch(batch.passwords);
            if(verification.tested.has_value()) { latest=hex_bytes(batch.passwords[*verification.tested]); }
            if(!verification.complete) { status="interrupted"; return; }
            progress.committed=batch.end; progress.valid+=batch.passwords.size();
            if(verification.furthest_tested.has_value()) progress.tested_count+=*verification.furthest_tested+1;
            status="running"; activity("recovering");
            if(matches.size()==records.size()) { status="recovered"; save(status); return; }
            if(eof) { status="exhausted"; save(status); return; }
            save(status,gpu!=nullptr);
            report_if_due();
            pipeline.advance();
        }
    }
    bool group_recovered(const Group& group) const {
        return std::all_of(group.second.begin(),group.second.end(),[this](auto i){return matches.count(records[i].id)!=0;});
    }
    BatchVerification verify_batch(const std::vector<Bytes>& passwords) {
        BatchVerification verification;
        if(passwords.empty()) return verification;
        for(const auto& group:groups) {
            if(cancelled) { verification.complete=false; return verification; }
            if(group_recovered(group)) continue;
            if(!verify_device_group(group,passwords,verification)) verify_shared_group(group,passwords,verification);
            if(!verification.complete) break;
        }
        return verification;
    }
    bool verify_device_group(const Group& group,const std::vector<Bytes>& passwords,BatchVerification& verification) {
        // A single exact-nonce WPA2 record can be filtered without downloading
        // all PMKs. Unsupported backends/record combinations use shared PMKs.
        if(!gpu || group.second.size()!=1) return false;
        const auto& record=records[group.second.front()];
        if(!exact_wpa2(record)) return false;
        auto result=gpu->derive_wpa2(passwords,group.first,record.contexts[0],record.eapol,record.tag,c.chunk,c.group);
        if(!result) return false;
        if(result->count!=passwords.size()) throw RecoveryError("GPU filtered batch count mismatch");
        progress.derivations+=result->count;
        report_filter();
        if(cancelled) { verification.complete=false; return true; }
        auto tested=passwords.size()-1;
        if(!result->hits.empty()) {
            const auto& hit=result->hits.front();
            if(hit.index>=passwords.size()) throw RecoveryError("GPU filtered batch index out of range");
            if(!record.verify(hit.pmk)) throw RecoveryError("GPU MIC filter hit failed CPU verification");
            tested=hit.index; record_match(record,passwords[hit.index],hit.pmk);
        }
        verification.mark_tested(tested);
        return true;
    }
    void verify_shared_group(const Group& group,const std::vector<Bytes>& passwords,BatchVerification& verification) {
        auto pmks=gpu?gpu->derive(passwords,group.first,4096,c.chunk,c.group).pmks
                     :cpu->derive(passwords,group.first,4096,&cancelled).pmks;
        if(!gpu && pmks.empty()) { verification.complete=false; return; }
        progress.derivations+=pmks.size();
        for(auto index:group.second) {
            const auto& record=records[index];
            if(matches.count(record.id)) continue;
            verify_record(record,passwords,pmks,verification);
            if(!verification.complete) return;
        }
    }
    static bool filter_matches(const Record& record,const Pmk& pmk,const std::optional<Bytes>& filtered,std::size_t index) {
        if(!filtered) return record.verify(pmk);
        if(!filtered->at(index)) return false;
        if(!record.verify(pmk)) throw RecoveryError("GPU MIC filter hit failed CPU verification");
        return true;
    }
    void verify_record(const Record& record,const std::vector<Bytes>& passwords,const std::vector<Pmk>& pmks,BatchVerification& verification) {
        std::optional<Bytes> filtered;
        if(gpu && exact_wpa2(record)) filtered=gpu->filter_wpa2(pmks,record.contexts[0],record.eapol,record.tag,c.group);
        if(filtered) report_filter();
        for(std::size_t i=0;i<pmks.size();++i) {
            if(cancelled) { verification.complete=false; return; }
            verification.mark_tested(i);
            if(!filter_matches(record,pmks[i],filtered,i)) continue;
            record_match(record,passwords[i],pmks[i]);
            return;
        }
    }
    void record_match(const Record& record,const Bytes& password,const Pmk& pmk) {
        if(auto independent=reference(password,record.ssid,4096);
           independent!=pmk || !record.verify(independent)) throw RecoveryError("GPU hit failed independent CPU verification");
        matches.try_emplace(record.id,password);
        std::cerr<<"FOUND line="<<record.line<<" ssid="<<json_string(display(record.ssid))<<" bssid="<<hex_bytes(record.ap)
            <<" password="<<json_string(display(password))<<" password_hex="<<hex_bytes(password)<<'\n'<<std::flush;
    }
    int exit_code() const {
        if(status=="recovered") return 0;
        if(status=="interrupted") return 3;
        if(status=="exhausted") return 2;
        return 4;
    }
    const Config& c;
    const std::vector<Record>& records;
    Candidates candidates;
    std::string identity;
    std::string latest;
    std::string hardware="null";
    std::string status="exhausted";
    Matches matches;
    RecoveryProgress progress;
    std::map<Bytes,std::vector<std::size_t>> groups;
    std::unique_ptr<Snapshot> session;
    std::unique_ptr<Snapshot> output;
    std::unique_ptr<Gpu> gpu;
    std::unique_ptr<Cpu> cpu;
    bool filter_reported=false;
    // Declared last: join the writer before the snapshots and their locks die.
    BackgroundTask checkpoint;
};

int recover(const Config& c,const std::vector<Record>& records,Input* hashes,const std::string& stdin_hash,std::size_t duplicates) {
    RecoveryRun run(c,records,hashes,stdin_hash);
    return run.run(duplicates);
}
}
void recovery_help() {
    std::cout<<"\nV2: capabilities --json | inspect --hashes FILE | preview --mode MODE [sources]\n"
        <<"  recover --hashes FILE --mode wordlist|mask|append|prepend [sources]\n"
        <<"Sources: --wordlist FILE, --wordlist-format text|hex, --mask PATTERN, --mask-file FILE\n"
        <<"  --charset1 SET .. --charset4 SET; --increment --increment-min N --increment-max N\n"
        <<"  Compact masks: ?H{10}, ?d{0,4}; cannot combine repetition with --increment\n"
        <<"  Hybrid minimum 0 includes the original word. Masks use bytes; tokens ?l ?u ?d ?h ?H ?s ?a ?b ?? ?1..?4.\n"
        <<"Execution: --backend cpu|opencl|vulkan|hip, --device-index N, --cpu-threads N, --batch-size N\n"
        <<"  --workgroup-size N, --pbkdf2-chunk-size N, --kernel-file FILE, --allow-software-vulkan\n"
        <<"Bounds: --candidate-offset N, --candidate-limit N, --time-limit SECONDS[s|m|h] (0=unlimited)\n"
        <<"Files: --results-file FILE, --checkpoint-file FILE or --resume-from FILE, --overwrite\n"
        <<"Reporting: --progress-json, --progress-interval SECONDS; preview --preview-count 0..100\n"
        <<"Verification: --nonce-error-corrections 0..1024; --hashes - reads stdin. No v1 aliases.\n";
}
int recovery_cli(int argc,char** argv) {
    if(argc==3 && std::string(argv[2])=="--help") { recovery_help(); return 0; }
    auto c=parse_recovery(argc,argv); std::size_t duplicates=0;
    Control controls;
#ifdef _WIN32
    // The API guardian closes this pipe on stop or parent death. Unlike forced
    // termination, EOF gives recovery time to publish a verified checkpoint.
    if(GetEnvironmentVariableA("WIFI_RECOVERY_PARENT_PIPE",nullptr,0)>0 && c.hashes!="-") {
        std::thread([] {
            char byte; DWORD count=0;
            ReadFile(GetStdHandle(STD_INPUT_HANDLE),&byte,1,&count,nullptr);
            cancelled=true;
        }).detach();
    }
#endif
    if(c.command=="preview" && c.hashes.empty()) { std::cout<<preview_json(c,source_scan(c))<<'\n'; return 0; }
    std::unique_ptr<Input> file; std::string stdin_hash;
    std::vector<Record> records;
    if(c.hashes=="-") {
#ifdef _WIN32
        // Preserve CRLF and Ctrl+Z bytes for validation and session identity.
        if(_setmode(_fileno(stdin),_O_BINARY)==-1) throw std::ios_base::failure("Cannot set stdin binary mode");
#endif
        records=read_records(std::cin,duplicates,stdin_hash);
    } else {
        file=std::make_unique<Input>(absolute_path(c.hashes));
        records=read_records(*file,duplicates);
    }
    for(auto& r:records) r.prepare(c.corrections);
    if(c.command=="inspect") { std::cout<<inspection_json(records,duplicates)<<'\n'; return 0; }
    workload_defaults(c,records);
    if(c.command=="preview") {
        auto output=preview_json(c,source_scan(c)); output.pop_back();
        std::cout<<output<<",\"input\":"<<inspection_json(records,duplicates)<<"}\n";
        return 0;
    }
    return recover(c,records,file.get(),stdin_hash,duplicates);
}
}
