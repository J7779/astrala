// Windows sandbox of untrusted programs (see sandbox.hpp for the policy; process_windows.cpp applies it at creation).
//
// Every sandboxed program runs in a job object of its own (process_windows.cpp): kill-on-close, no breakaway, the UI
// restrictions (no desktop switching, no clipboard, no USER handles of other processes, no global atoms, no system
// parameters or display settings, no logoff), and with fork = false an active-process limit of 1 plus the
// child-process policy PROCESS_CREATION_CHILD_PROCESS_RESTRICTED. On top of that, one of three confinements, picked by
// the policy; each run gets its own security identifier (SID) and only that SID is given access:
//
// 1. AppContainer (network none, or full; Files::listed, and read_all / write_all with Network::none, see below)
//    A fresh AppContainer profile per run ("Astrala.Sandbox.<random>", deleted when the run ends). An AppContainer
//    process is Low integrity and passes an access check only where the object also grants its AppContainer SID (or
//    ALL APPLICATION PACKAGES, which Windows' own folders and registry keys grant): it cannot read the user's profile,
//    other folders, other processes or the core. For the run the AppContainer SID gets an access entry (ACE) on
//    exactly: each `read` path (read + execute), each `write` path (read, write, delete; the path is also labelled
//    Low integrity for the run, since a Low process cannot write to the Medium objects files default to), each `hide`
//    path (deny everything, and see HideUse: no inherited entries for the run), the program file, the `<program>.d` folder beside it and the DLLs directly beside it
//    (read + execute; programs inside the Windows folder are readable already). Folder entries are inheritable, so
//    "more specific wins" (an explicit entry on a nested path comes before the inherited one in the access check).
//    Network: none = no capabilities (no network at all, loopback included); full = internetClient,
//    internetClientServer and privateNetworkClientServer (Internet and local network; loopback to processes outside
//    the container stays closed: Windows allows that only with an administrator's exemption).
//    TEMP and TMP point at the container's own temp folder (as Linux gives the sandbox a fresh /tmp).
//    AppContainers can only reach listed paths, so read_all and write_all with Network::none are narrowed to the
//    listed paths (stricter than asked: the program gets "access denied" for anything else; callers on Windows list
//    what such a program reads).
//
// 2. Restricted token, Low integrity (Network::loopback with Files::listed: the local engines)
//    llama-server, sd-server and whisper-server listen on 127.0.0.1 for the core, and the core cannot connect to an
//    AppContainer over loopback without an administrator's exemption. So these run under a restricted token made from
//    the core's own token (CreateRestrictedToken, no administrator rights needed): all privileges removed but "bypass
//    traverse checking", integrity Low, and the restricting SIDs {run SID, Everyone, Users, RESTRICTED, the logon SID}.
//    Every access must then pass a second check against the restricting SIDs: the program reads what every account on
//    this computer may read (Windows' and the installed programs' folders, and folders outside the profiles that are
//    open to all users) plus exactly what the run SID is given (the same entries as in 1), and the window station /
//    desktop (logon SID; the job's UI limits still apply). The user's own folders name only the user, SYSTEM and
//    Administrators, so they stay closed. (ALL APPLICATION PACKAGES would be narrower, but Windows refuses package
//    SIDs in a restricted token: CreateRestrictedToken fails with error 87.) Low integrity stops writes to anything
//    not labelled Low and opening the core's process; the token's default DACL names the run SID so the program can
//    open its own objects.
//    What this case does NOT protect: the network. Without an administrator-installed filter (WFP) Windows cannot
//    stop a non-AppContainer process from connecting out, so a compromised engine can open connections anywhere
//    (Linux refuses them with seccomp). It can only send what it can read: the listed files (the model) and nothing
//    of the user's.
//
// 3. Restricted token mirroring the user (read_all / write_all with Network::loopback or full: MCP servers, the
//    agent's shell, probes)
//    Restricting SIDs = the user, every enabled group of the core's token, and the run SID, so the program reaches what
//    the user reaches, except `hide` paths: a deny entry for the run SID fails the second check. read_all: Low
//    integrity, `write` paths labelled Low for the run (writes elsewhere fail: no write up). write_all: Medium
//    integrity (writes everywhere the user may). Network as the host's (loopback is not enforced, as in 2).
//
// Access entries and labels are added just before the program starts and removed (labels restored) when it has ended
// (detail::SandboxRun's deleter, run by Process). Changes made by several runs at once are serialised (AclLock:
// also between programs of the same session) and counted per path for labels. If the core dies before cleaning up, the entries stay behind but name a
// SID that no process can ever have again (random per run): they grant nothing. Fails closed: when any step cannot be
// done (no AppContainer support, an access entry that cannot be written, ...), the program is not started
// ("unavailable"); never unconfined.
#include <windows.h>
// after windows.h:
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <map>
#include <mutex>

#include "astrala/base/ids.hpp"
#include "astrala/proc/sandbox.hpp"
#include "process_windows.hpp"
#include "sandbox_windows.hpp"
#include "win_util.hpp"

namespace astrala::proc {
namespace detail {
namespace {

namespace stdfs = std::filesystem;
using Sid = std::vector<std::byte>;

constexpr DWORD kReadMask = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
constexpr DWORD kWriteMask = FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE | FILE_DELETE_CHILD;
constexpr DWORD kDenyMask = FILE_ALL_ACCESS;

enum class Mode { app_container, restricted_listed, restricted_all };
enum class Grant { read, write, deny };

PSID psid(const Sid& s) { return const_cast<std::byte*>(s.data()); }   // the Win32 APIs take non-const SIDs

Result<Sid> copy_sid(PSID sid) {
    if (sid == nullptr || ::IsValidSid(sid) == 0) return fail("io", "invalid SID");
    const DWORD len = ::GetLengthSid(sid);
    Sid out(len);
    if (::CopySid(len, out.data(), sid) == 0) return fail("io", "CopySid failed");
    return out;
}

Result<Sid> well_known(WELL_KNOWN_SID_TYPE type) {
    DWORD len = SECURITY_MAX_SID_SIZE;
    Sid out(len);
    if (::CreateWellKnownSid(type, nullptr, out.data(), &len) == 0) return fail("io", "CreateWellKnownSid failed: " + win::last_error_text());
    out.resize(len);
    return out;
}

// S-1-9-<four random sub-authorities>: a resource-manager SID no account or process has; one per run.
Result<Sid> random_sid() {
    SID_IDENTIFIER_AUTHORITY rm = SECURITY_RESOURCE_MANAGER_AUTHORITY;
    std::array<DWORD, 4> sub{};
    for (auto& s : sub) s = static_cast<DWORD>(ids::random_u64());
    PSID raw = nullptr;
    if (::AllocateAndInitializeSid(&rm, 4, sub[0], sub[1], sub[2], sub[3], 0, 0, 0, 0, &raw) == 0) {
        return fail("io", "AllocateAndInitializeSid failed: " + win::last_error_text());
    }
    auto out = copy_sid(raw);
    ::FreeSid(raw);
    return out;
}

// ---------------------------------------------------------------------------------------------- access entries

std::mutex& acl_mutex() {
    static std::mutex mu;
    return mu;
}

// Held while an access list or a label is read, changed and written back. Two programs of Astrala (a second server, the
// command line, the tests) do this on the same files, such as the document extractor: without a lock they share, one
// writes back the list it read before the other's entry was added, and the other's program cannot start.
class AclLock {
public:
    AclLock() : here_(acl_mutex()) {
        static const HANDLE shared = ::CreateMutexW(nullptr, FALSE, L"Local\\Astrala.Sandbox.AccessLists");
        if (shared == nullptr) return;   // the lock within this process remains
        const DWORD rc = ::WaitForSingleObject(shared, 10'000);   // bounded: nobody can hold up every sandbox for good
        if (rc == WAIT_OBJECT_0 || rc == WAIT_ABANDONED) held_ = shared;
    }
    ~AclLock() {
        if (held_ != nullptr) (void)::ReleaseMutex(held_);
    }
    AclLock(const AclLock&) = delete;
    AclLock& operator=(const AclLock&) = delete;

private:
    std::lock_guard<std::mutex> here_;
    HANDLE held_ = nullptr;
};

// Reads the DACL and its protection; the caller frees `sd`.
Status read_dacl(const stdfs::path& p, PACL& dacl, win::LocalPtr<void>& sd, bool& is_protected) {
    PSECURITY_DESCRIPTOR raw = nullptr;
    dacl = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(p.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                             nullptr, &raw);
    if (rc != ERROR_SUCCESS) return fail("unavailable", std::format("cannot read the access list of {}: {}", p.string(), win::error_text(rc)));
    sd.reset(raw);
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev = 0;
    is_protected = ::GetSecurityDescriptorControl(raw, &ctl, &rev) != 0 && (ctl & SE_DACL_PROTECTED) != 0;
    return {};
}

Status write_dacl(const stdfs::path& p, PACL dacl, bool is_protected) {
    const SECURITY_INFORMATION si =
        DACL_SECURITY_INFORMATION | (is_protected ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
    std::wstring name = p.native();
    const DWORD rc = ::SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, si, nullptr, nullptr, dacl, nullptr);
    if (rc != ERROR_SUCCESS) return fail("unavailable", std::format("cannot change the access list of {}: {}", p.string(), win::error_text(rc)));
    return {};
}

Status add_ace(const stdfs::path& p, const Sid& sid, Grant g, bool folder) {
    AclLock lock;
    PACL old = nullptr;
    win::LocalPtr<void> sd;
    bool prot = false;
    if (auto st = read_dacl(p, old, sd, prot); !st) return st;
    if (old == nullptr) {
        // A NULL DACL lets everyone in already; an entry cannot narrow that for a deny.
        if (g != Grant::deny) return {};
        return fail("unavailable", std::format("{} has no access list: it cannot be hidden from the sandbox", p.string()));
    }
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = g == Grant::read ? kReadMask : g == Grant::write ? kWriteMask : kDenyMask;
    ea.grfAccessMode = g == Grant::deny ? DENY_ACCESS : GRANT_ACCESS;
    ea.grfInheritance = folder ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(psid(sid));   // TRUSTEE_IS_SID: the pointer is a SID
    PACL updated = nullptr;
    const DWORD rc = ::SetEntriesInAclW(1, &ea, old, &updated);
    if (rc != ERROR_SUCCESS) return fail("unavailable", "SetEntriesInAcl failed: " + win::error_text(rc));
    win::LocalPtr<ACL> owned(updated);
    return write_dacl(p, updated, prot);
}

// Removes every entry naming `sid` (best effort: errors are ignored, the entries then name a SID nobody has).
void remove_aces(const stdfs::path& p, const Sid& sid) noexcept {
    try {
        AclLock lock;
        PACL old = nullptr;
        win::LocalPtr<void> sd;
        bool prot = false;
        if (!read_dacl(p, old, sd, prot) || old == nullptr) return;
        std::vector<std::byte> buf(old->AclSize);
        auto* acl = reinterpret_cast<ACL*>(buf.data());   // ACL storage
        if (::InitializeAcl(acl, old->AclSize, old->AclRevision) == 0) return;
        bool removed = false;
        for (DWORD i = 0; i < old->AceCount; ++i) {
            void* ace = nullptr;
            if (::GetAce(old, i, &ace) == 0) return;
            const auto* header = static_cast<ACE_HEADER*>(ace);
            if (header->AceType == ACCESS_ALLOWED_ACE_TYPE || header->AceType == ACCESS_DENIED_ACE_TYPE) {
                // Both ACE layouts are {header, mask, SID}.
                auto* sid_start = &static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart;
                if (::EqualSid(reinterpret_cast<PSID>(sid_start), psid(sid)) != 0) {   // the SID inside the ACE
                    removed = true;
                    continue;
                }
            }
            if (::AddAce(acl, old->AclRevision, MAXDWORD, ace, header->AceSize) == 0) return;
        }
        if (removed) (void)write_dacl(p, acl, prot);
    } catch (...) {
    }
}

// ------------------------------------------------------------------------------------- hidden paths (AppContainer)

// The access check of an AppContainer looks only for entries that ALLOW its SID: a deny entry naming that SID does not
// count, so a hidden path inside a readable folder would stay readable through the entry it inherits. For the run such
// a path therefore inherits nothing: its inherited entries are copied into its own (protected) access list, without
// those for the run and for all app packages. Counted per path; undone when the last run that hides the path ends.
using Bytes = std::vector<std::byte>;
struct HideUse {
    int users = 0;
    bool changed = false;          // the path had inherited entries (or entries for all app packages) to take care of
    bool was_protected = false;
    std::vector<Bytes> copied;     // inherited entries written as the path's own
    std::vector<Bytes> dropped;    // own entries for all app packages, left out
};
std::map<std::wstring, HideUse>& hide_uses() {
    static std::map<std::wstring, HideUse> uses;   // guarded by acl_mutex()
    return uses;
}

// The SID of a plain allow or deny entry; nullptr for the other kinds.
PSID ace_sid(void* ace) {
    const auto type = static_cast<ACE_HEADER*>(ace)->AceType;
    if (type != ACCESS_ALLOWED_ACE_TYPE && type != ACCESS_DENIED_ACE_TYPE) return nullptr;
    return reinterpret_cast<PSID>(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart);   // both are {header, mask, SID}
}

// Allows every app package (or every restricted one), this run included.
bool allows_app_packages(void* ace) {
    static const std::array<Result<Sid>, 2> all = {well_known(WinBuiltinAnyPackageSid), [] {
        PSID raw = nullptr;
        if (::ConvertStringSidToSidW(L"S-1-15-2-2", &raw) == 0) return Result<Sid>(fail("io", "invalid SID"));
        win::LocalPtr<void> owned(raw);
        return copy_sid(raw);
    }()};
    if (static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE) return false;
    return std::ranges::any_of(all, [&](const auto& s) { return s && ::EqualSid(ace_sid(ace), psid(*s)) != 0; });
}

Status write_entries(const stdfs::path& p, const std::vector<Bytes>& entries, DWORD revision, bool is_protected) {
    std::size_t size = sizeof(ACL);
    for (const auto& e : entries) size += e.size();
    if (size > 0xFFF8) return fail("unavailable", std::format("the access list of {} is too long", p.string()));
    size = (size + 3) & ~std::size_t{3};
    Bytes buf(size);
    auto* acl = reinterpret_cast<ACL*>(buf.data());   // ACL storage
    if (::InitializeAcl(acl, static_cast<DWORD>(size), revision) == 0) return fail("unavailable", "InitializeAcl failed");
    for (const auto& e : entries) {
        Bytes copy = e;
        if (::AddAce(acl, revision, MAXDWORD, copy.data(), static_cast<DWORD>(copy.size())) == 0)
            return fail("unavailable", "AddAce failed: " + win::last_error_text());
    }
    return write_dacl(p, acl, is_protected);
}

// After the run's entries were added: takes away what `p` inherits for `sid` and for all app packages.
Status stop_inheriting(const stdfs::path& p, const Sid& sid) {
    AclLock lock;
    PACL old = nullptr;
    win::LocalPtr<void> sd;
    bool prot = false;
    if (auto st = read_dacl(p, old, sd, prot); !st) return st;
    if (old == nullptr) return fail("unavailable", std::format("{} has no access list: it cannot be hidden from the sandbox", p.string()));
    auto& uses = hide_uses();
    auto it = uses.find(p.native());
    if (it != uses.end()) {   // hidden already by another run: nothing is inherited (this run's entry included)
        ++it->second.users;
        return {};
    }
    HideUse use;
    use.users = 1;
    use.was_protected = prot;
    std::vector<Bytes> entries;
    for (DWORD i = 0; i < old->AceCount; ++i) {
        void* ace = nullptr;
        if (::GetAce(old, i, &ace) == 0) return fail("unavailable", "GetAce failed: " + win::last_error_text());
        auto* header = static_cast<ACE_HEADER*>(ace);
        const bool inherited = (header->AceFlags & INHERITED_ACE) != 0;
        const bool packages = allows_app_packages(ace);
        const PSID who = ace_sid(ace);
        const bool this_run = who != nullptr && ::EqualSid(who, psid(sid)) != 0;
        const auto* bytes = static_cast<const std::byte*>(ace);
        Bytes copy(bytes, bytes + header->AceSize);
        if (inherited) {
            use.changed = true;
            if (packages || this_run) continue;   // inherited again when the path inherits again
            reinterpret_cast<ACE_HEADER*>(copy.data())->AceFlags &= static_cast<BYTE>(~INHERITED_ACE);
            use.copied.push_back(copy);
        } else if (packages) {
            use.changed = true;
            use.dropped.push_back(std::move(copy));
            continue;
        }
        entries.push_back(std::move(copy));
    }
    if (use.changed) {
        if (auto st = write_entries(p, entries, old->AclRevision, true); !st) return st;
    }
    uses.emplace(p.native(), std::move(use));
    return {};
}

// Undoes stop_inheriting: the copies go, the entries left out come back, and the path inherits again.
void inherit_again(const stdfs::path& p) noexcept {
    try {
        AclLock lock;
        auto& uses = hide_uses();
        auto it = uses.find(p.native());
        if (it == uses.end() || --it->second.users > 0) return;
        const HideUse use = std::move(it->second);
        uses.erase(it);
        if (!use.changed) return;
        PACL old = nullptr;
        win::LocalPtr<void> sd;
        bool prot = false;
        if (!read_dacl(p, old, sd, prot) || old == nullptr) return;
        std::vector<Bytes> entries;
        for (DWORD i = 0; i < old->AceCount; ++i) {
            void* ace = nullptr;
            if (::GetAce(old, i, &ace) == 0) return;
            if ((static_cast<ACE_HEADER*>(ace)->AceFlags & INHERITED_ACE) != 0) continue;
            const auto* bytes = static_cast<const std::byte*>(ace);
            entries.emplace_back(bytes, bytes + static_cast<ACE_HEADER*>(ace)->AceSize);
        }
        for (const auto& c : use.copied) {   // the last equal one: the path's own entries come first
            const auto at = std::ranges::find(entries.rbegin(), entries.rend(), c);
            if (at != entries.rend()) entries.erase(std::next(at).base());
        }
        entries.insert(entries.end(), use.dropped.begin(), use.dropped.end());
        (void)write_entries(p, entries, old->AclRevision, use.was_protected);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------------------------- integrity labels

struct LabelUse {
    int users = 0;
    std::vector<std::byte> previous;   // the explicit label SACL before the first run changed it (empty: none)
};
std::map<std::wstring, LabelUse>& label_uses() {
    static std::map<std::wstring, LabelUse> uses;   // guarded by acl_mutex()
    return uses;
}

Status write_label(const stdfs::path& p, PACL sacl) {
    std::wstring name = p.native();
    const DWORD rc = ::SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl);
    if (rc != ERROR_SUCCESS) return fail("unavailable", std::format("cannot change the integrity label of {}: {}", p.string(), win::error_text(rc)));
    return {};
}

// Labels `p` Low (no write up stays): a Low process may then write there. Counted per path.
Status label_low(const stdfs::path& p, bool folder) {
    AclLock lock;
    auto& use = label_uses()[p.native()];
    if (use.users > 0) {
        ++use.users;
        return {};
    }
    PACL old = nullptr;
    PSECURITY_DESCRIPTOR raw = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(p.c_str(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr,
                                             &old, &raw);
    win::LocalPtr<void> sd(raw);
    if (rc != ERROR_SUCCESS) {
        label_uses().erase(p.native());
        return fail("unavailable", std::format("cannot read the integrity label of {}: {}", p.string(), win::error_text(rc)));
    }
    std::vector<std::byte> previous;
    if (old != nullptr) {
        for (DWORD i = 0; i < old->AceCount; ++i) {
            void* ace = nullptr;
            if (::GetAce(old, i, &ace) == 0) continue;
            const auto* header = static_cast<ACE_HEADER*>(ace);
            if (header->AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE && (header->AceFlags & INHERITED_ACE) == 0) {
                const auto* bytes = static_cast<const std::byte*>(ace);
                previous.assign(bytes, bytes + header->AceSize);
            }
        }
    }
    auto low = well_known(WinLowLabelSid);
    if (!low) {
        label_uses().erase(p.native());
        return std::unexpected(low.error());
    }
    std::vector<std::byte> buf(sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) + low->size());
    auto* acl = reinterpret_cast<ACL*>(buf.data());   // ACL storage
    const DWORD flags = folder ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : 0u;
    if (::InitializeAcl(acl, static_cast<DWORD>(buf.size()), ACL_REVISION) == 0 ||
        ::AddMandatoryAce(acl, ACL_REVISION, flags, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, psid(*low)) == 0) {
        label_uses().erase(p.native());
        return fail("unavailable", "cannot build an integrity label: " + win::last_error_text());
    }
    if (auto st = write_label(p, acl); !st) {
        label_uses().erase(p.native());
        return st;
    }
    use.users = 1;
    use.previous = std::move(previous);
    return {};
}

void restore_label(const stdfs::path& p) noexcept {
    try {
        AclLock lock;
        auto it = label_uses().find(p.native());
        if (it == label_uses().end()) return;
        if (--it->second.users > 0) return;
        std::vector<std::byte> buf(sizeof(ACL) + it->second.previous.size() + 8);
        auto* acl = reinterpret_cast<ACL*>(buf.data());   // ACL storage
        if (::InitializeAcl(acl, static_cast<DWORD>(buf.size()), ACL_REVISION) != 0) {
            if (!it->second.previous.empty()) {
                (void)::AddAce(acl, ACL_REVISION, MAXDWORD, it->second.previous.data(),
                               static_cast<DWORD>(it->second.previous.size()));
            }
            (void)write_label(p, acl);
        }
        label_uses().erase(it);
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------------------------- policy checks

bool bad_path(const stdfs::path& p) {
    return !p.is_absolute() || p.native().size() > 4096 || win::is_special_path(p);
}

stdfs::path real(const stdfs::path& p) {
    std::error_code ec;
    auto r = stdfs::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : r;
}

bool under(const stdfs::path& root, const stdfs::path& p) {
    auto r = root.lexically_normal().native();
    auto s = p.lexically_normal().native();
    const auto lower = [](std::wstring& w) {
        for (auto& c : w) c = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    };
    lower(r);
    lower(s);
    if (!r.empty() && r.back() != L'\\') r.push_back(L'\\');
    return s.starts_with(r);
}

stdfs::path windows_folder() {
    std::array<wchar_t, MAX_PATH + 1> buf{};
    const UINT n = ::GetSystemWindowsDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    if (n == 0 || n >= buf.size()) return stdfs::path(L"C:\\Windows");
    return stdfs::path(std::wstring(buf.data(), n));
}

}   // namespace

// ---------------------------------------------------------------------------------------------- one run

struct SandboxRun {
    std::wstring profile;                                // AppContainer profile to delete ("" if none)
    Sid sid;                                             // the run's SID
    std::vector<stdfs::path> aces;                       // paths with an entry for `sid`, in the order added
    std::vector<stdfs::path> labels;                     // paths labelled Low by this run
    std::vector<stdfs::path> hidden;                     // paths that inherit nothing during this run (AppContainer)
    win::Handle token;                                   // restricted token
    std::vector<Sid> capability_sids;
    std::vector<SID_AND_ATTRIBUTES> capabilities;
    SECURITY_CAPABILITIES security{};

    SandboxRun() = default;
    SandboxRun(const SandboxRun&) = delete;
    SandboxRun& operator=(const SandboxRun&) = delete;
    ~SandboxRun() {
        for (auto it = labels.rbegin(); it != labels.rend(); ++it) restore_label(*it);
        for (auto it = hidden.rbegin(); it != hidden.rend(); ++it) inherit_again(*it);
        for (auto it = aces.rbegin(); it != aces.rend(); ++it) remove_aces(*it, sid);
        token.reset();
        if (!profile.empty()) (void)::DeleteAppContainerProfile(profile.c_str());
    }

    Status grant(const stdfs::path& p, Grant g) {
        std::error_code ec;
        const auto st = stdfs::status(p, ec);
        if (ec || !stdfs::exists(st)) return {};   // nothing there to reach (as a bind of a missing path)
        const bool folder = stdfs::is_directory(st);
        if (auto r = add_ace(p, sid, g, folder); !r) return r;
        aces.push_back(p);
        return {};
    }

    Status label(const stdfs::path& p) {
        std::error_code ec;
        const auto st = stdfs::status(p, ec);
        if (ec || !stdfs::exists(st)) return {};
        if (auto r = label_low(p, stdfs::is_directory(st)); !r) return r;
        labels.push_back(p);
        return {};
    }

    Status hide(const stdfs::path& p) {
        std::error_code ec;
        const auto st = stdfs::status(p, ec);
        if (ec || !stdfs::exists(st)) return {};
        if (auto r = stop_inheriting(p, sid); !r) return r;
        hidden.push_back(p);
        return {};
    }
};

void SandboxRunDeleter::operator()(SandboxRun* run) const noexcept { delete run; }

namespace {

Status grant_program(SandboxRun& run, const stdfs::path& program) {
    if (under(windows_folder(), program)) return {};   // Windows' own programs are readable to the sandbox already
    if (auto st = run.grant(program, Grant::read); !st) return st;
    const stdfs::path dir = program.parent_path();
    stdfs::path tools = dir / (program.stem().native() + L".d");
    if (auto st = run.grant(tools, Grant::read); !st) return st;
    std::error_code ec;
    for (const auto& e : stdfs::directory_iterator(dir, ec)) {   // the DLLs the loader takes from the program's folder
        std::wstring ext = e.path().extension().native();
        for (auto& c : ext) c = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
        std::error_code fec;
        if (ext == L".dll" && e.is_regular_file(fec)) {
            if (auto st = run.grant(e.path(), Grant::read); !st) return st;
        }
    }
    return {};
}

Status grant_listed(SandboxRun& run, const SandboxPolicy& policy, bool low_writes) {
    for (const auto& p : policy.read) {
        if (auto st = run.grant(real(p), Grant::read); !st) return st;
    }
    for (const auto& p : policy.write) {
        if (auto st = run.grant(real(p), Grant::write); !st) return st;
        if (low_writes) {
            if (auto st = run.label(real(p)); !st) return st;
        }
    }
    for (const auto& p : policy.hide) {
        if (auto st = run.grant(real(p), Grant::deny); !st) return st;
        if (!run.profile.empty()) {   // an AppContainer passes over the deny entry
            if (auto st = run.hide(real(p)); !st) return st;
        }
    }
    return {};
}

struct TokenInfo {
    Sid user;
    std::vector<Sid> groups;   // enabled, not deny-only, not the integrity label
    Sid logon;                 // the logon SID (empty if none)
};

Result<TokenInfo> token_info(HANDLE token) {
    TokenInfo t;
    auto user = win::current_user_sid();
    if (!user) return std::unexpected(user.error());
    t.user = std::move(*user);
    DWORD size = 0;
    (void)::GetTokenInformation(token, TokenGroups, nullptr, 0, &size);
    if (size == 0 || size > 1024 * 1024) return fail("unavailable", "cannot read the token's groups");
    std::vector<std::byte> buf(size);
    if (::GetTokenInformation(token, TokenGroups, buf.data(), size, &size) == 0) {
        return fail("unavailable", "cannot read the token's groups: " + win::last_error_text());
    }
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(buf.data());   // the buffer holds a TOKEN_GROUPS
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
        const auto& g = groups->Groups[i];   // NOLINT: Win32 flexible array
        if ((g.Attributes & SE_GROUP_INTEGRITY) != 0 || (g.Attributes & SE_GROUP_USE_FOR_DENY_ONLY) != 0) continue;
        if ((g.Attributes & SE_GROUP_ENABLED) == 0) continue;
        auto s = copy_sid(g.Sid);
        if (!s) return std::unexpected(s.error());
        if ((g.Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) t.logon = *s;
        t.groups.push_back(std::move(*s));
    }
    return t;
}

// The restricted token of modes 2 and 3.
Result<win::Handle> restricted_token(const SandboxRun& run, Mode mode, bool low) {
    HANDLE raw = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
                           &raw) == 0) {
        return fail("unavailable", "OpenProcessToken failed: " + win::last_error_text());
    }
    win::Handle mine(raw);
    auto info = token_info(mine.get());
    if (!info) return std::unexpected(info.error());
    std::vector<Sid> restricting = {run.sid};
    if (mode == Mode::restricted_listed) {
        // What a program needs to start at all: Windows' folders (Users), its loader's shared objects (Everyone, and
        // RESTRICTED, the entry Windows keeps for such tokens).
        for (const auto type : {WinWorldSid, WinBuiltinUsersSid, WinRestrictedCodeSid}) {
            auto s = well_known(type);
            if (!s) return std::unexpected(s.error());
            restricting.push_back(std::move(*s));
        }
        if (!info->logon.empty()) restricting.push_back(info->logon);
    } else {
        restricting.push_back(info->user);
        for (auto& g : info->groups) restricting.push_back(g);
    }
    std::vector<SID_AND_ATTRIBUTES> sids;
    for (const auto& s : restricting) sids.push_back({psid(s), 0});
    HANDLE rt = nullptr;
    if (::CreateRestrictedToken(mine.get(), DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, static_cast<DWORD>(sids.size()),
                                sids.data(), &rt) == 0) {
        return fail("unavailable", "CreateRestrictedToken failed: " + win::last_error_text());
    }
    win::Handle token(rt);
    if (low) {
        auto low_sid = well_known(WinLowLabelSid);
        if (!low_sid) return std::unexpected(low_sid.error());
        TOKEN_MANDATORY_LABEL tml{};
        tml.Label.Sid = psid(*low_sid);
        tml.Label.Attributes = SE_GROUP_INTEGRITY;
        if (::SetTokenInformation(token.get(), TokenIntegrityLevel, &tml,
                                  static_cast<DWORD>(sizeof tml + low_sid->size())) == 0) {
            return fail("unavailable", "cannot lower the token's integrity: " + win::last_error_text());
        }
    }
    // Default DACL of what the program creates (its process and thread objects included): the user, SYSTEM and the
    // run SID, so that the program passes the restricted check on its own objects and the core can still open them.
    auto system = well_known(WinLocalSystemSid);
    if (!system) return std::unexpected(system.error());
    const std::array<const Sid*, 3> owners = {&info->user, &*system, &run.sid};
    DWORD acl_len = sizeof(ACL);
    for (const auto* s : owners) acl_len += static_cast<DWORD>(sizeof(ACCESS_ALLOWED_ACE) + s->size());
    std::vector<std::byte> buf(acl_len);
    auto* acl = reinterpret_cast<ACL*>(buf.data());   // ACL storage
    if (::InitializeAcl(acl, acl_len, ACL_REVISION) == 0) return fail("unavailable", "InitializeAcl failed");
    for (const auto* s : owners) {
        if (::AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, psid(*s)) == 0) return fail("unavailable", "AddAccessAllowedAce failed");
    }
    TOKEN_DEFAULT_DACL dd{acl};
    if (::SetTokenInformation(token.get(), TokenDefaultDacl, &dd, sizeof dd) == 0) {
        return fail("unavailable", "cannot set the token's default DACL: " + win::last_error_text());
    }
    return token;
}

Status validate(const SandboxPolicy& policy) {
    for (const auto* list : {&policy.read, &policy.write, &policy.hide}) {
        for (const auto& p : *list) {
            if (bad_path(p)) return fail("invalid", std::format("invalid sandbox path: {}", p.string()));
        }
    }
    return {};
}

Status probe() {
    // AppContainer profiles (Windows 8+; Wine and some stripped systems lack them) and restricted tokens.
    const std::wstring name = L"Astrala.Sandbox.Probe." + std::to_wstring(::GetCurrentProcessId());
    PSID sid = nullptr;
    const HRESULT hr = ::CreateAppContainerProfile(name.c_str(), name.c_str(), L"Astrala sandbox probe", nullptr, 0, &sid);
    if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        return fail("unavailable", std::format("The sandbox for untrusted programs is not available: AppContainer profiles "
                                               "cannot be created (HRESULT 0x{:08X}). Nothing is started without it.",
                                               static_cast<unsigned>(hr)));
    }
    if (sid != nullptr) ::FreeSid(sid);
    (void)::DeleteAppContainerProfile(name.c_str());
    HANDLE raw = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &raw) == 0) {
        return fail("unavailable", "The sandbox for untrusted programs is not available: " + win::last_error_text());
    }
    win::Handle mine(raw);
    HANDLE rt = nullptr;
    if (::CreateRestrictedToken(mine.get(), DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &rt) == 0) {
        return fail("unavailable", "The sandbox for untrusted programs is not available: restricted tokens cannot be "
                                   "made (" + win::last_error_text() + ").");
    }
    ::CloseHandle(rt);
    return {};
}

}   // namespace

Result<SandboxLaunch> prepare_sandbox(const SandboxPolicy& policy, const stdfs::path& program, const stdfs::path& cwd) {
    if (auto st = validate(policy); !st) return std::unexpected(st.error());
    if (auto st = sandbox_available(); !st) return std::unexpected(st.error());
    using F = SandboxPolicy::Files;
    using N = SandboxPolicy::Network;
    Mode mode = Mode::app_container;
    if (policy.network == N::none) {
        mode = Mode::app_container;   // read_all / write_all narrowed to the listed paths (see the top of this file)
    } else if (policy.files == F::listed) {
        mode = policy.network == N::loopback ? Mode::restricted_listed : Mode::app_container;
    } else {
        mode = Mode::restricted_all;
    }

    SandboxLaunch launch;
    launch.run.reset(new SandboxRun());
    SandboxRun& run = *launch.run;
    launch.deny_children = !policy.fork;
    if (cwd.empty() && mode != Mode::restricted_all) launch.cwd = windows_folder();

    if (mode == Mode::app_container) {
        run.profile = std::format(L"Astrala.Sandbox.{}", win::widen(ids::token_hex(12)).value_or(L"x"));
        if (policy.network == N::full) {
            for (const auto type : {WinCapabilityInternetClientSid, WinCapabilityInternetClientServerSid,
                                    WinCapabilityPrivateNetworkClientServerSid}) {
                auto s = well_known(type);
                if (!s) return std::unexpected(s.error());
                run.capability_sids.push_back(std::move(*s));
            }
            for (const auto& s : run.capability_sids) run.capabilities.push_back({psid(s), SE_GROUP_ENABLED});
        }
        PSID sid = nullptr;
        const HRESULT hr = ::CreateAppContainerProfile(run.profile.c_str(), run.profile.c_str(), L"Astrala sandbox",
                                                       run.capabilities.empty() ? nullptr : run.capabilities.data(),
                                                       static_cast<DWORD>(run.capabilities.size()), &sid);
        if (FAILED(hr)) {
            run.profile.clear();
            return fail("unavailable", std::format("The sandbox (AppContainer) cannot be created (HRESULT 0x{:08X}).",
                                                   static_cast<unsigned>(hr)));
        }
        auto copied = copy_sid(sid);
        ::FreeSid(sid);
        if (!copied) return std::unexpected(copied.error());
        run.sid = std::move(*copied);
        run.security.AppContainerSid = psid(run.sid);
        run.security.Capabilities = run.capabilities.empty() ? nullptr : run.capabilities.data();
        run.security.CapabilityCount = static_cast<DWORD>(run.capabilities.size());
        if (auto st = grant_listed(run, policy, true); !st) return std::unexpected(st.error());
        if (auto st = grant_program(run, program); !st) return std::unexpected(st.error());
        // The container's own temp folder (removed with the profile).
        PWSTR sid_text = nullptr;
        if (::ConvertSidToStringSidW(psid(run.sid), &sid_text) != 0) {
            win::LocalPtr<wchar_t> owned_text(sid_text);
            PWSTR folder = nullptr;
            if (SUCCEEDED(::GetAppContainerFolderPath(sid_text, &folder)) && folder != nullptr) {
                const stdfs::path own(folder);   // %LOCALAPPDATA%\Packages\<profile>\AC
                const stdfs::path temp = own / L"Temp";
                ::CoTaskMemFree(folder);
                // CreateProcess points LOCALAPPDATA at the container's folder and fails (error 203) without one to change.
                launch.env.emplace_back("LOCALAPPDATA", win::narrow(own.parent_path().parent_path().parent_path().native()));
                std::error_code ec;
                if (stdfs::is_directory(temp, ec)) {
                    const std::string t = win::narrow(temp.native());
                    launch.env.emplace_back("TEMP", t);
                    launch.env.emplace_back("TMP", t);
                }
            }
        }
        launch.capabilities = &run.security;
        return launch;
    }

    auto sid = random_sid();
    if (!sid) return std::unexpected(sid.error());
    run.sid = std::move(*sid);
    const bool low = mode == Mode::restricted_listed || policy.files == F::read_all;
    if (mode == Mode::restricted_listed) {
        if (auto st = grant_listed(run, policy, true); !st) return std::unexpected(st.error());
        if (auto st = grant_program(run, program); !st) return std::unexpected(st.error());
    } else {
        if (auto st = grant_listed(run, policy, low); !st) return std::unexpected(st.error());
    }
    auto token = restricted_token(run, mode, low);
    if (!token) return std::unexpected(token.error());
    run.token = std::move(*token);
    launch.token = run.token.get();
    return launch;
}

}   // namespace detail

// ---------------------------------------------------------------------------------------------- public API

Status sandbox_available() {
    static const Status probed = detail::probe();
    return probed;
}

Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, std::string_view profile, const std::filesystem::path& profile_path) {
    if (profile.empty() || profile.size() > kMaxSandboxProfile || profile.find('\0') != std::string_view::npos) {
        return fail("invalid", "invalid sandbox profile");
    }
    if (options.argv.empty()) return fail("invalid", "empty argument vector");
    if (!profile_path.is_absolute()) return fail("invalid", "the profile path must be absolute");
    return fail("unavailable", "Seatbelt profiles exist only on macOS; the program is not started without its sandbox.");
}

Result<SpawnOptions> wrap_in_sandbox(SpawnOptions options, const SandboxPolicy& policy, const std::filesystem::path& profile_path,
                                     bool write_profile) {
    (void)write_profile;   // Windows writes no profile file: the policy travels in options.sandbox
    if (options.argv.empty()) return fail("invalid", "empty argument vector");
    if (!profile_path.is_absolute()) return fail("invalid", "the profile path must be absolute");
    if (auto st = detail::validate(policy); !st) return std::unexpected(st.error());
    if (auto st = sandbox_available(); !st) return std::unexpected(st.error());
    auto exe = resolve_executable(options.argv.front(), options.lookup, options.env.get("PATH").value_or(""));
    if (!exe) return std::unexpected(exe.error());
    options.argv.front() = win::narrow(detail::real(*exe).native());
    options.lookup = Lookup::absolute_only;
    options.sandbox = std::make_shared<const SandboxPolicy>(policy);
    return options;
}

Result<std::vector<std::string>> bubblewrap_arguments(const SandboxPolicy&, const std::filesystem::path&,
                                                      const std::filesystem::path&, int) {
    return fail("unavailable", "bubblewrap exists only on Linux");
}

int signal_sandboxed(pid_t pid, int sig) noexcept {
    if (pid <= 0 || pid > 0xFFFFFFFFLL) {
        errno = ESRCH;
        return -1;
    }
    if (sig == 0) {
        if (pid_alive(pid)) return 0;
        errno = ESRCH;
        return -1;
    }
    if (!detail::is_ending_signal(sig)) {
        errno = EINVAL;
        return -1;
    }
    HANDLE h = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) {
        errno = ::GetLastError() == ERROR_ACCESS_DENIED ? EPERM : ESRCH;
        return -1;
    }
    win::Handle owned(h);
    if (::WaitForSingleObject(owned.get(), 0) == WAIT_OBJECT_0) {
        errno = ESRCH;
        return -1;
    }
    if (::TerminateProcess(owned.get(), detail::ended_exit_code(sig)) == 0) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

}   // namespace astrala::proc
