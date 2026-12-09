#include "Common.h"
#include "WebTemplates.h"

int main(int argc, char **argv)
{
    using namespace SudaGureum;
    try
    {
        const WebTemplates templates(argc > 1 ? argv[1] : "Web");
        auto check = [](bool result, const char *message)
        {
            if(!result) throw std::runtime_error(message);
        };
        TemplateData view("message", "구름 <em>& \"quoted\" 'single'</em>");
        TemplateData link("target", "/history?conversation=1&before=2\" data-probe=\"unsafe");
        link.set("label", "Go <&> \"구름\"");
        TemplateData links(TemplateData::type::list);
        links.push_back(link);
        view.set("links", links);
        view.set("page_open", "<script>untrusted view field</script>");
        const auto page = templates.render("feedback", view);
        check(page.find("<p>구름 &lt;em&gt;&amp; &quot;quoted&quot; &apos;single&apos;&lt;/em&gt;</p>") != page.npos,
            "Raw display text was not escaped once");
        check(page.find("href=\"/history?conversation=1&amp;before=2&quot; data-probe=&quot;unsafe\"") != page.npos,
            "Quoted attribute text was not escaped");
        check(page.find("Go &lt;&amp;&gt; &quot;구름&quot;") != page.npos, "Link label was not escaped");
        check(page.find("<h1>SudaGureum</h1>") != page.npos && page.find("untrusted view field") == page.npos,
            "View data replaced a registered partial");

        TemplateData message("message_id", "9007199254741000");
        message.set("received_at", "2026-12-01 00:00:00");
        message.set("nickname", "닉<&\"'");
        message.set("message", " <script>& \"구름\" 'single'");
        TemplateData outcome("submission_id", "id\" data-probe=\"unsafe");
        outcome.set("status", "Send failed: <&> \"거절\"");
        outcome.set("visible", true);
        message.set("outcome", outcome);
        auto row = templates.render("history_row", message);
        check(row.find("id=\"message-9007199254741000\" data-archive-id=\"9007199254741000\"") != row.npos,
            "Message anchors changed");
        check(row.find("<pre> &lt;script&gt;&amp; &quot;구름&quot; &apos;single&apos;</pre>") != row.npos &&
            row.find("닉&lt;&amp;&quot;&apos;") != row.npos, "Message/nickname text was not escaped once");
        check(row.find("data-submission-id=\"id&quot; data-probe=&quot;unsafe\"") != row.npos &&
            row.find("Send failed: &lt;&amp;&gt; &quot;거절&quot;") != row.npos,
            "Submission outcome text or attribute was not escaped");
        message.set("action", true);
        row = templates.render("history_row", message);
        check(row.find("<em>* 닉&lt;&amp;&quot;&apos; &lt;script&gt;&amp; &quot;구름&quot; &apos;single&apos;</em>") != row.npos,
            "ACTION text or spacing changed");
        message.set("message", "");
        outcome.set("visible", false);
        outcome.set("status", "");
        message.set("outcome", outcome);
        row = templates.render("history_row", message);
        check(row.find("<em>* 닉&lt;&amp;&quot;&apos;</em>") != row.npos &&
            row.find("role=\"status\" hidden></p>") != row.npos, "Empty action or successful outcome visibility changed");

        TemplateData gap("gap_id", "42");
        gap.set("stopped_at", "2026-12-01 00:00:00 UTC");
        auto interval = templates.render("collection_gap", gap);
        check(interval.find("Collection stopped: 2026-12-01 00:00:00 UTC. Not yet resumed. Before the first archived message.") != interval.npos,
            "Open gap before the first message changed");
        gap.set("uncertain", true);
        gap.set("left_at", "2026-12-01 00:01:00 UTC");
        gap.set("resumed_at", "2026-12-01 00:02:00 UTC");
        TemplateData boundary("target", "/history?before=9007199254741001&conversation=2\" data-probe=\"unsafe");
        boundary.set("kind", "interruption");
        gap.set("earlier_messages", boundary);
        interval = templates.render("collection_gap", gap);
        check(interval.find("The interruption time is unknown. Deliberate absence requested:") != interval.npos &&
            interval.find("Resumed: 2026-12-01 00:02:00 UTC.") != interval.npos &&
            interval.find("href=\"/history?before=9007199254741001&amp;conversation=2&quot; data-probe=&quot;unsafe\"") != interval.npos,
            "Uncertain gap, later absence, resumed time or scoped boundary changed");
        gap.set("planned", true);
        interval = templates.render("collection_gap", gap);
        check(interval.find("Planned absence began:") != interval.npos && interval.find("Last confirmed activity:") == interval.npos,
            "Planned absence was described as an uncertain outage");

        TemplateData selected("conversation_id", "99");
        selected.set("conversation_kind", "peer"); selected.set("conversation_target", "Peer<&>");
        selected.set("is_peer", true); selected.set("is_channel", false); selected.set("user_id", "fixture");
        selected.set("server_key", "fixture-server"); selected.set("latest_url", "/history?conversation=99");
        TemplateData privateView("conversation", selected);
        const auto privatePage = templates.render("history", privateView);
        check(privatePage.find("id=\"composer\"") != privatePage.npos &&
            privatePage.find("name=\"conversation\" value=\"99\"") != privatePage.npos &&
            privatePage.find("id=\"channel-members\"") == privatePage.npos &&
            privatePage.find("id=\"channel-topic\"") == privatePage.npos &&
            privatePage.find("id=\"collection\"") == privatePage.npos, "Peer history required channel markup");
        TemplateData peer("conversation_id", "99"); peer.set("conversation_target", "Peer<&>");
        peer.set("history_url", "/history?conversation=99");
        const auto peerRow = templates.render("peer_row", peer);
        check(peerRow.find("Peer&lt;&amp;&gt;") != peerRow.npos &&
            peerRow.find("data-unread-conversation=\"99\"") != peerRow.npos,
            "Registered peer partial or escaping failed");

        std::vector<std::future<void>> requests;
        for(int index = 0; index < 32; ++index)
            requests.push_back(std::async(std::launch::async, [&, index]
            {
                for(int repeat = 0; repeat < 4; ++repeat)
                {
                    const auto login = templates.render("login", {"failed", index % 2 != 0});
                    check((login.find("Incorrect user ID or password.") != login.npos) == (index % 2 != 0),
                        "Concurrent sign-in state leaked");
                    const auto message = "Request <" + std::to_string(index) + ">";
                    const auto feedback = templates.render("feedback", {"message", message});
                    check(feedback.find("<p>Request &lt;" + std::to_string(index) + "&gt;</p>") != feedback.npos,
                        "Concurrent feedback state leaked");
                }
            }));
        for(auto &request : requests) request.get();
        std::cout << "PASS: raw display/attribute escaping, independent partial lookup and concurrent render state\n";
    }
    catch(const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
