#include "Common.h"

#include "WebHistoryRoutes.h"
#include "HttpServer.h"
#include "IrcParser.h"
#include "WebChannelRoutes.h"
#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"
#include "WebServerRoutes.h"
#include "WebSessionRoutes.h"

namespace SudaGureum
{
    namespace HistoryView
    {
        const char *topicState(const User::TopicInfo &topic)
        {
            return topic.current_ ? "current" : topic.text_ ? "last_known" : "waiting";
        }

        TemplateData historyRowData(const LogLine &message)
        {
            TemplateData view("message_id", std::to_string(message.id_));
            view.set("received_at", std::format("{:%F %T}", std::chrono::floor<std::chrono::seconds>(message.time_)));
            view.set("nickname", message.nickname_);
            const auto action = ircActionText(message.message_);
            view.set("action", action.has_value());
            view.set("message", action ? std::string(*action) : message.message_);
            if(message.sendState_)
            {
                std::string status;
                switch(*message.sendState_)
                {
                case Submission::Pending: status = "Sending…"; break;
                case Submission::AwaitingFeedback: status = "Waiting for IRC feedback…"; break;
                case Submission::Failed: status = "Send failed: " + message.sendError_; break;
                case Submission::Unknown: status = "Send outcome unknown"; break;
                case Submission::Sent: status = message.sendError_; break;
                }
                TemplateData outcome("submission_id", message.submissionId_);
                outcome.set("status", status);
                outcome.set("visible", !status.empty());
                view.set("outcome", outcome);
            }
            return view;
        }

        std::string collectionStatusText(CollectionInfo::State state)
        {
            switch(state)
            {
            case CollectionInfo::Waiting: return "Waiting to join the channel for the first time.";
            case CollectionInfo::Collecting: return "Collecting messages.";
            case CollectionInfo::Interrupted: return "Collection stopped. Waiting to rejoin the channel.";
            case CollectionInfo::Absent: return "Collection is paused by choice.";
            default: return "Collection status is unavailable. Check the server logs.";
            }
        }

        TemplateData collectionGapData(const CollectionGap &gap, std::optional<int64_t> channel)
        {
            auto utc = [](std::chrono::system_clock::time_point time)
            {
                return std::format("{:%F %T} UTC", std::chrono::floor<std::chrono::seconds>(time));
            };
            TemplateData view("gap_id", std::to_string(gap.id_));
            view.set("planned", gap.reason_ == CollectionGap::PlannedAbsence);
            view.set("uncertain", gap.uncertainStart_);
            view.set("stopped_at", utc(gap.stoppedAt_));
            if(gap.reason_ == CollectionGap::Outage && gap.leftAt_)
                view.set("left_at", utc(*gap.leftAt_));
            if(gap.resumedAt_) view.set("resumed_at", utc(*gap.resumedAt_));
            if(gap.afterMessageId_ != 0)
            {
                const auto target = historyUrl(channel, gap.afterMessageId_ == std::numeric_limits<int64_t>::max() ?
                    std::nullopt : std::optional(gap.afterMessageId_ + 1));
                TemplateData link("target", target);
                link.set("kind", gap.reason_ == CollectionGap::PlannedAbsence ? "absence" : "interruption");
                view.set("earlier_messages", link);
            }
            return view;
        }

        MembershipView membershipView(const User::MembershipInfo &membership)
        {
            using State = User::MembershipInfo;
            const auto state = membership.state_;
            const bool joinedOrStopped = state == State::Joined || state == State::Stopped;
            return {membershipStatusText(membership), joinedOrStopped ? "Leave channel" : "Cancel join",
                joinedOrStopped || state == State::Joining || state == State::Refused,
                state == State::Archived, state == State::Refused};
        }
    }

    namespace
    {
        using namespace HistoryView;

        const char *topicStatusText(const User::TopicInfo &topic)
        {
            return topic.current_ ? "Current topic." : topic.text_ ? "Last known topic." : "Waiting for topic from IRC.";
        }

        void channelHistory(const UserContext &context, const HttpRequest &request, HttpResponse &response, const WebTemplates &templates)
        {
            // History keys come only from the signed-in account's saved server and channel catalogs.
            auto user = Users::instance().user(context.userId());
            if(!user)
            {
                redirect(response, templates, "/login");
                return;
            }
            const auto selection = resolveConversation(*user, request.queries_);
            const auto conversation = std::get_if<Conversation>(&selection);
            if(!conversation)
            {
                TemplateData view("message", "This history link is invalid.");
                TemplateData links(TemplateData::type::list);
                TemplateData latest("target", "/history");
                latest.set("label", "Refresh to latest");
                links.push_back(latest);
                TemplateData channels("target", "/channels");
                channels.set("label", "Channels");
                links.push_back(channels);
                view.set("links", links);
                const auto error = std::get<ConversationError>(selection);
                templateResponse(response, templates, conversationErrorStatus(error), "feedback", view);
                return;
            }
            const auto &server = conversation->server_;
            const auto &record = conversation->channel_;
            const auto &channel = record.channel_;
            const auto selector = request.queries_.contains("channel") ? std::optional(record.id_) : std::nullopt;
            const auto latestUrl = historyUrl(selector);
            int64_t beforeId = 0, messageId = 0;
            if(!onlyParameters(request.queries_, {"channel", "before", "message"}) ||
                !positiveBoundary(request.queries_, "before", beforeId) || !positiveBoundary(request.queries_, "message", messageId) ||
                (messageId && (!selector || beforeId)))
            {
                feedbackResponse(response, templates, 400, "This history link is invalid.", latestUrl, "Refresh to latest"); return;
            }
            // Capture durable progress before rendering so WSS can continue from the HTTPS message boundary.
            const auto initialRevision = user->archive().submissionChanges(server.name_, channel, 0, 0).revision_;
            const bool earlier = beforeId || messageId;
            const auto latest = earlier ? user->archive().readRecentMessages(server.name_, channel, 1) : std::vector<LogLine>{};
            // One extra matching row determines whether an earlier page exists.
            constexpr size_t pageSize = 100;
            std::vector<LogLine> messages;
            bool hasEarlier;
            if(messageId)
            {
                auto passage = user->archive().readMessageContext(server.name_, channel, messageId, pageSize / 2, pageSize / 2);
                if(!passage)
                {
                    feedbackResponse(response, templates, 404, "Message not found in this channel.", latestUrl, "Refresh to latest"); return;
                }
                messages = std::move(*passage);
                hasEarlier = messages.size() > pageSize / 2 && messages[pageSize / 2].id_ == messageId;
            }
            else
            {
                messages = beforeId ? user->archive().readEarlierMessages(server.name_, channel, beforeId, pageSize + 1) :
                    user->archive().readRecentMessages(server.name_, channel, pageSize + 1);
                hasEarlier = messages.size() > pageSize;
            }
            if(hasEarlier) messages.erase(messages.begin());
            const auto cursor = earlier ? (latest.empty() ? 0 : latest.back().id_) : (messages.empty() ? 0 : messages.back().id_);
            auto view = channelListData(*user, context);
            // Keep selected-channel fields out of the navigation partial's parent scope.
            auto selected = serverIdentityData(server, context);
            selected.set("user_id", context.userId());
            selected.set("channel_id", std::to_string(record.id_));
            selected.set("channel_name", channel);
            selected.set("latest_url", latestUrl);
            selected.set("composer_scope", context.userId() + ":" + server.name_ + ":" + channel);
            const auto membership = membershipView(user->membershipInfo(server.name_, channel));
            selected.set("membership_status", membership.status_);
            selected.set("can_leave", membership.canLeave_);
            selected.set("leave_label", membership.leaveLabel_);
            selected.set("can_rejoin", membership.canRejoin_);
            const auto topic = user->topicInfo(server.name_, channel);
            selected.set("topic_state", topicState(topic));
            selected.set("topic_revision", std::to_string(topic.revision_));
            selected.set("topic_status", topicStatusText(topic));
            selected.set("has_topic", topic.text_.has_value());
            if(topic.text_) selected.set("topic_text", topic.text_->empty() ? "No topic is set." : *topic.text_);
            const auto collection = user->collectionInfo(server.name_, channel);
            selected.set("collection_cursor", std::to_string(collection.gaps_.empty() ? 0 : collection.gaps_.back().id_));
            selected.set("collection_status", collectionStatusText(collection.state_));
            selected.set("has_gaps", !collection.gaps_.empty());
            TemplateData gaps(TemplateData::type::list);
            for(const auto &gap : collection.gaps_) gaps.push_back(collectionGapData(gap, selector));
            selected.set("gaps", gaps);
            selected.set("empty", messages.empty());
            selected.set("empty_text", beforeId ? "No earlier messages." : "No messages have been received in this channel yet.");
            selected.set("cursor", std::to_string(cursor));
            selected.set("revision", std::to_string(initialRevision));
            selected.set("earlier", earlier ? "true" : "false");
            selected.set("caption", messageId ? "Message in context" : beforeId ? "Earlier messages" : "Recent messages");
            TemplateData rows(TemplateData::type::list);
            for(const auto &message : messages) rows.push_back(historyRowData(message));
            selected.set("messages", rows);
            const auto attempts = user->recentSubmissions(server.name_, channel);
            selected.set("has_attempts", !attempts.empty());
            TemplateData recoveries(TemplateData::type::list);
            for(const auto &attempt : attempts)
            {
                TemplateData recovery("submission_id", attempt.id_);
                recovery.set("status", attempt.state_ == Submission::Unknown ? "Send outcome unknown" :
                    attempt.state_ == Submission::Failed ? "Send failed: " + attempt.error_ :
                    attempt.state_ == Submission::Pending ? "Sending…" : attempt.error_);
                recovery.set("text", attempt.text_);
                recoveries.push_back(recovery);
            }
            selected.set("attempts", recoveries);
            if(hasEarlier) selected.set("earlier_url", historyUrl(selector, messages.front().id_));
            view.set("conversation", selected);
            templateResponse(response, templates, 200, "history", view);
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
        }
    }

    void registerHistoryPages(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    signInPage(response, templates);
                else
                    channelHistory(context, request, response, templates);
                return true;
            });

        server.registerResourceProcessor("/history",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    redirect(response, templates, "/login");
                else
                    channelHistory(context, request, response, templates);
                return true;
            });
    }
}
