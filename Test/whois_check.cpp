#include "Common.h"
#include "Whois.h"

namespace
{
    using namespace SudaGureum;
    using namespace std::chrono_literals;
    const Whois::Clock::time_point start{100s};
    void check(bool condition, const char *text) { if(!condition) throw std::runtime_error(text); }
    bool same(std::string_view a, std::string_view b)
    {
        auto fold = [](unsigned char c) { if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if(c == '[') c = '{'; if(c == ']') c = '}'; if(c == '\\') c = '|'; if(c == '^') c = '~'; return c; };
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
            [&](auto x, auto y) { return fold(x) == fold(y); });
    }
    IrcMessage numeric(std::string code, std::vector<std::string> args) { return IrcMessage("local", std::move(code), std::move(args)); }
    IrcMessage identity(std::string nick = "Peer", std::string real = "Private realname")
    { return numeric("311", {"Collector", nick, "private-user", "private-host", "*", real}); }
    IrcMessage end(std::string nick = "Peer") { return numeric("318", {"Collector", nick, "End of WHOIS"}); }
    void begin(Whois &q, std::string nick = "Peer", std::string label = {}, Whois::Clock::time_point now = start)
    {
        check(!q.begin(nick, label, now, now, same), "Query was refused");
        check(q.dispatch(now), "Query dispatch failed");
    }
    Whois::Reply reply(Whois &q, IrcMessage msg, std::string label = {}, Whois::Clock::time_point now = start)
    { return q.receive(msg, label, "Collector", now, same); }

    void validation()
    {
        for(const auto &bad : {"", "Peer Other", "Peer,Other", "irc.example Peer", "Peer*", "?Peer", ":Peer",
            "#chan", "&chan", "+chan", "Peer!user", "Peer@host", "-Peer", "1Peer", "Peer\r\nQUIT", "Peer\t"})
            check(!Whois::validNickname(bad), "Unsafe target accepted");
        check(!Whois::validNickname(std::string("Peer\0Other", 10)), "NUL accepted");
        check(!Whois::validNickname(std::string("\xc0\xaf", 2)), "Invalid UTF-8 accepted");
        check(Whois::validNickname("ÃƒÂªÃ‚ÂµÃ‚Â¬ÃƒÂ«Ã‚Â¦Ã¢â‚¬Å¾") && Whois::validNickname("Peer-12_[]"), "Valid nickname refused");
        check(Whois::validNickname(std::string(504, 'A')) && !Whois::validNickname(std::string(505, 'A')), "Line limit wrong");
        check(Whois::validNickname(std::string(432, 'A'), 64) &&
            !Whois::validNickname(std::string(433, 'A'), 64), "Label overhead omitted");
    }

    void matching()
    {
        Whois q; begin(q, "Peer[", "whois-attempt-1");
        check(!reply(q, identity("Peer["), "old-send").result_, "Wrong label matched");
        check(!reply(q, identity("Other"), "whois-attempt-1").result_, "Wrong nick matched");
        auto otherRecipient = identity("Peer["); otherRecipient.params_[0] = "Other";
        reply(q, otherRecipient, "whois-attempt-1");
        auto missing = reply(q, end("Peer["), "whois-attempt-1");
        check(missing.result_ && missing.result_->error_ == "whois_refused", "Wrong recipient established identity");
        begin(q, "Peer[", "whois-attempt-2", start + 1s);
        reply(q, identity("pEER{"), "whois-attempt-2", start + 1s);
        reply(q, numeric("312", {"Collector", "peer{", "private-server", "Server description"}), "whois-attempt-2", start + 1s);
        reply(q, numeric("330", {"Collector", "peer{", "private-account", "Logged in"}), "whois-attempt-2", start + 1s);
        reply(q, numeric("301", {"Collector", "peer{", "private-away <&>"}), "whois-attempt-2", start + 1s);
        auto done = reply(q, end("peer{"), "whois-attempt-2", start + 1s);
        check(done.result_ && done.result_->error_.empty() && done.result_->account_ == "private-account" &&
            done.result_->away_ == "private-away <&>" && done.result_->server_ == "private-server", "Optional details missing");
        auto json = done.result_->json(); rapidjson::Document parsed; parsed.Parse(json.c_str());
        check(!parsed.HasParseError() && std::string(parsed["nickname"].GetString()) == "pEER{", "Result JSON invalid");
        Whois minimal; begin(minimal); reply(minimal, identity());
        auto result = reply(minimal, end()).result_;
        check(result && !result->account_ && !result->away_ && !result->server_, "Missing fields were invented");
        check(result->json().find("account") == std::string::npos, "Missing field serialized");
        check(reply(q, identity("Peer["), "whois-attempt-1").private_, "Late details were not private");
    }

    void lifecycle()
    {
        Whois q; begin(q);
        check(std::string(q.begin("Other", {}, start, start, same)) == "whois_busy", "Repeated click queued");
        q.cancel(); check(q.drains() == 1, "Cancel discarded plain drain");
        check(std::string(q.begin("Peer", {}, start + 500ms, start + 500ms, same)) == "whois_rate_limited", "Cooldown missing");
        check(std::string(q.begin("pEER", {}, start + 1s, start + 1s, same)) == "whois_draining", "Nick reuse bypassed drain");
        check(reply(q, identity()).private_ && !q.pending(), "Late identity resurrected query");
        reply(q, end());
        begin(q, "Peer", {}, start + 1s); reply(q, identity(), {}, start + 1s);
        check(reply(q, end(), {}, start + 1s).result_->error_.empty(), "Drain did not permit retry");
        begin(q, "Next", {}, start + 2s);
        check(!q.expire(start + 9999ms), "Deadline fired early");
        auto timeout = q.expire(start + 10s);
        check(timeout && timeout->error_ == "whois_timeout" && q.drains() == 1, "Timeout failed");
        Whois delayed;
        check(std::string(delayed.begin("Peer", {}, start, start + 8s, same)) == "whois_timeout", "Delayed dispatch reset deadline");
        check(!delayed.begin("Peer", {}, start, start, same), "Reservation refused"); delayed.cancel();
        check(!delayed.drains(), "Unsent request created a drain");
        Whois atDeadline; begin(atDeadline);
        auto expiredEnd = reply(atDeadline, end(), {}, start + 8s);
        check(expiredEnd.result_ && expiredEnd.result_->error_ == "whois_timeout" && !atDeadline.drains(), "Boundary end lost timeout or drain");
        Whois reset; begin(reset); check(!reset.drains(), "New attempt inherited markers");
    }

    void failures()
    {
        Whois q; begin(q);
        auto unrelated = reply(q, numeric("401", {"Collector", "#send", "unrelated private send error"}));
        check(!unrelated.private_ && !unrelated.result_ && q.pending(), "Unrelated 401 stolen");
        auto generic = reply(q, numeric("461", {"Collector", "WHOIS", "not attributable"}));
        check(!generic.private_ && q.pending(), "Unlabelled generic failure stolen");
        auto refusal = reply(q, numeric("402", {"Collector", "Peer", "generic error"}));
        check(!refusal.private_ && q.pending(), "Unlabelled generic target error stolen");
        auto unknown = reply(q, numeric("401", {"Collector", "Peer", "Private error detail"}));
        check(unknown.private_ && unknown.result_->error_ == "whois_not_found" && q.drains() == 1, "Unknown nick not drained");
        reply(q, end()); begin(q, "Peer", "whois-failure-2", start + 1s);
        auto labelled = reply(q, numeric("461", {"Collector", "WHOIS", "Private error detail"}), "whois-failure-2", start + 1s);
        check(labelled.private_ && labelled.result_->error_ == "whois_refused", "Labelled failure ignored");
        begin(q, "Peer", "whois-failure-3", start + 2s);
        auto fail = reply(q, IrcMessage("FAIL", {"WHOIS", "REFUSED", "private text"}), "whois-failure-3", start + 2s);
        check(fail.result_ && fail.result_->error_ == "whois_refused", "WHOIS FAIL ignored");
        check(reply(q, numeric("311", {"malformed"})).private_, "Unsolicited malformed details not private");
        check(!reply(q, numeric("404", {"Collector", "#send", "ordinary"})).private_, "Generic error redacted globally");
    }

    void limits()
    {
        Whois lines; begin(lines);
        for(size_t i = 0; i < Whois::MaxLines; ++i) check(!reply(lines, identity()).result_, "Reply line bound too low");
        check(reply(lines, identity()).result_->error_ == "whois_overflow" && lines.drains() == 1, "Reply line overflow unbounded");
        Whois extensions; begin(extensions, "Peer", "whois-extension-1");
        for(size_t i = 0; i < Whois::MaxLines; ++i)
            check(!reply(extensions, numeric("999", {"Collector", "Peer", "extension detail"}), "whois-extension-1").result_, "Extension bound too low");
        check(reply(extensions, numeric("999", {"Collector", "Peer", "extension detail"}), "whois-extension-1").result_->error_ ==
            "whois_overflow", "Labelled extension replies escaped bounds");
        Whois bytes; begin(bytes);
        check(reply(bytes, identity("Peer", std::string(8192, 'a'))).result_->error_ == "whois_overflow", "Byte bound missing");
        Whois encoded; begin(encoded);
        reply(encoded, identity("Peer", std::string(1500, '\x01')));
        check(reply(encoded, end()).result_->error_ == "whois_overflow" && !encoded.drains(), "Encoded JSON bound missing");
        Whois markers;
        for(size_t i = 0; i < Whois::MaxDrains; ++i)
        {
            begin(markers, "Peer" + std::to_string(i), {}, start + std::chrono::seconds(i)); markers.cancel();
        }
        check(markers.drains() == 32 && std::string(markers.begin("New", {}, start + 32s, start + 32s, same)) ==
            "whois_refused", "Drain capacity unbounded");
        reply(markers, end("Peer0"), {}, start + 32s);
        begin(markers, "New", {}, start + 32s);
        Whois invalid; begin(invalid);
        auto bad = reply(invalid, identity("Peer", std::string("\xff", 1)));
        check(bad.result_->error_ == "whois_refused", "Invalid result UTF-8 accepted");
    }

    void startup()
    {
        Whois q; q.startup(IrcMessage("WHOIS", {"remote", "Peer,Other"}));
        check(std::string(q.begin("Peer", {}, start, start, same)) == "whois_startup_overlap", "Overlapping startup target unguarded");
        begin(q, "Distinct");
        reply(q, identity("Distinct"));
        check(reply(q, end("Distinct")).result_->error_.empty(), "Unrelated startup WHOIS disabled lookup");
        check(reply(q, identity()).private_, "Startup details leaked");
        reply(q, numeric("401", {"Collector", "Peer", "not found"}));
        check(std::string(q.begin("Peer", {}, start + 1s, start + 1s, same)) == "whois_startup_overlap", "Startup 401 ended tail early");
        reply(q, end()); reply(q, end("Other")); begin(q, "New", {}, start + 1s);
        Whois wildcard; wildcard.startup(IrcMessage("whois", {"*"}));
        check(std::string(wildcard.begin("Peer", {}, start, start, same)) == "whois_startup_overlap", "Ambiguous startup query allowed");
        begin(wildcard, "Peer", "whois-independent-1");
        Whois duplicate; duplicate.startup(IrcMessage("WHOIS", {"Peer,Peer"}));
        reply(duplicate, end());
        check(std::string(duplicate.begin("Peer", {}, start, start, same)) == "whois_startup_overlap", "Duplicate startup stream collapsed");
        reply(duplicate, end()); begin(duplicate);
    }

    void deliveryCauses()
    {
        Whois q; begin(q);
        const auto nativeExpiry = q.expire(start + 8s);
        check(nativeExpiry && nativeExpiry->error_ == "whois_timeout", "Native expiry missing");
        check(std::string(Whois::deliveryError(true, start, start + 8s)) == "whois_timeout",
            "Native-first expiry was converted to stale");
        check(std::string(Whois::deliveryError(true, start, start + 9s)) == "whois_timeout",
            "Late roster wake-up was converted to stale");
        check(!Whois::deliveryError(true, start, start + 7999ms), "Live delivery timed out early");
        check(std::string(Whois::deliveryError(false, start, start + 1s)) == "whois_stale",
            "Real scope loss was not classified separately");
    }

    void mappingRetirement()
    {
        auto ascii = [](std::string_view a, std::string_view b) { return ircNicknameKey(a, "ascii") == ircNicknameKey(b, "ascii"); };
        Whois q; begin(q, "Peer[");
        q.mappingChanged("ascii"); q.cancel();
        check(std::string(q.begin("Peer{", {}, start + 1s, start + 1s, ascii, "ascii")) == "whois_draining",
            "Narrower fold admitted an alias of a retired plain stream");
        const auto late = q.receive(numeric("401", {"Collector", "Peer{", "late-private-error"}), {}, "Collector", start + 1s, ascii);
        check(late.private_ && !late.result_, "Late 401 alias escaped private routing");
        q.receive(end("Peer{"), {}, "Collector", start + 1s, ascii);
        check(!q.begin("Peer{", {}, start + 1s, start + 1s, ascii, "ascii") && q.dispatch(start + 1s),
            "Identified old terminator did not permit retry");
        q.receive(identity("Peer{"), {}, "Collector", start + 1s, ascii);
        check(q.receive(end("Peer{"), {}, "Collector", start + 1s, ascii).result_->error_.empty(), "Retry after alias drain failed");

        Whois feedback; feedback.startup(IrcMessage("PRIVMSG", {"Peer[", "startup"}));
        for(int i = 0; i < 100; ++i) { feedback.mappingChanged("ascii"); feedback.mappingChanged("rfc1459"); }
        feedback.mappingChanged("ascii");
        check(!feedback.begin("Distinct", {}, start, start, ascii, "ascii") && feedback.dispatch(start),
            "Initial nondefault 005 globally disabled unrelated plain WHOIS");
        feedback.cancel();
        check(std::string(feedback.begin("Peer{", {}, start + 1s, start + 1s, ascii, "ascii")) == "whois_startup_overlap",
            "Old-fold startup alias lost its target exclusion");
        Whois labelled; begin(labelled, "Peer["); labelled.mappingChanged("ascii"); labelled.cancel();
        begin(labelled, "Peer{", "whois-after-fold-1", start + 1s);
        check(!labelled.receive(identity("Peer{"), {}, "Collector", start + 1s, ascii).result_, "Old plain reply entered labelled query");
        reply(labelled, identity("Peer{"), "whois-after-fold-1", start + 1s);
        check(reply(labelled, end("Peer{"), "whois-after-fold-1", start + 1s).result_->error_.empty(), "Labelled lookup failed");
    }

    void startupFeedback()
    {
        Whois q; q.startup(IrcMessage("PRIVMSG", {"Peer", "startup text"}));
        check(std::string(q.begin("Peer", {}, start, start, same)) == "whois_startup_overlap",
            "Plain lookup overlapped same-target startup PRIVMSG feedback");
        begin(q, "Distinct");
        auto unrelated = reply(q, numeric("401", {"Collector", "Peer", "delayed startup failure"}));
        check(!unrelated.private_ && !unrelated.result_ && q.pending(), "Startup generic 401 was swallowed");
        reply(q, identity("Distinct")); check(reply(q, end("Distinct")).result_->error_.empty(), "Distinct lookup failed");

        Whois mixed; mixed.startup(IrcMessage("WHOIS", {"Peer"}));
        mixed.startup(IrcMessage("PRIVMSG", {"Peer", "startup text"}));
        auto ambiguous = reply(mixed, numeric("401", {"Collector", "Peer", "ambiguous failure"}));
        check(!ambiguous.private_ && !ambiguous.result_, "Startup WHOIS marker stole PRIVMSG feedback");
        reply(mixed, end());
        check(std::string(mixed.begin("Peer", {}, start, start, same)) == "whois_startup_overlap",
            "WHOIS terminator cleared unrelated PRIVMSG feedback exclusion");
        begin(mixed, "Peer", "whois-feedback-1");
        check(!reply(mixed, numeric("401", {"Collector", "Peer", "generic failure"})).private_ && mixed.pending(),
            "Unlabelled generic error entered labelled lookup");
        check(reply(mixed, numeric("401", {"Collector", "Peer", "labelled refusal"}), "whois-feedback-1").result_->error_ ==
            "whois_not_found", "Exact WHOIS label did not attribute 401");

        Whois drained; begin(drained); drained.cancel();
        drained.startup(IrcMessage("PRIVMSG", {"Peer", "startup text"}));
        check(!reply(drained, numeric("401", {"Collector", "Peer", "late generic"})).private_ && drained.drains() == 1,
            "Drain marker swallowed ambiguous generic feedback");
        Whois channel; channel.startup(IrcMessage("PRIVMSG", {"#send", "ordinary startup channel text"})); begin(channel);
        Whois selector; selector.startup(IrcMessage("PRIVMSG", {"Peer@server", "remote target"}));
        check(std::string(selector.begin("Peer", {}, start, start, same)) == "whois_startup_overlap",
            "Unresolved startup selector allowed plain attribution");
    }

}

int main()
{
    try
    {
        validation(); matching(); lifecycle(); failures(); limits(); startup(); mappingRetirement(); startupFeedback(); deliveryCauses();
        Whois advisory;
        check(!advisory.ownsDetail("Peer", "", same), "Idle WHOIS stole a send advisory");
        advisory.startup(IrcMessage("PRIVMSG", {"Peer", "startup"}));
        check(advisory.ownsDetail("Peer", "", same) && !advisory.ownsDetail("Other", "", same),
            "Startup feedback detail ownership was not target-scoped");
        check(!advisory.ownsDetail("Peer", "send-label", same) && advisory.ownsDetail("Other", "whois-label", same),
            "Private WHOIS labels overlapped exact send labels");
        Whois pendingAdvisory; begin(pendingAdvisory);
        check(pendingAdvisory.ownsDetail("Peer", "", same), "Active WHOIS lost its 301 claim");
        pendingAdvisory.cancel();
        check(pendingAdvisory.ownsDetail("Peer", "", same), "Retired WHOIS lost its 301 claim");

        std::cout << "PASS: WHOIS validation, correlation, privacy routing, deadlines, drains, bounds and startup tails\n";
    }
    catch(const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
