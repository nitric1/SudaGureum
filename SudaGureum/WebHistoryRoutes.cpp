#include "Common.h"

#include "WebHistoryRoutes.h"
#include "Archive.h"
#include "HttpServer.h"
#include "IrcParser.h"
#include "RapidJson.h"
#include "User.h"
#include "WebChannelRoutes.h"
#include "WebConversation.h"
#include "WebRequests.h"
#include "WebResponses.h"
#include "WebServerRoutes.h"
#include "WebSessionRoutes.h"
#include "WebTemplates.h"
#include "WebUnreadRoutes.h"

namespace SudaGureum
{
    namespace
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
            const bool notice = message.logType_ == LogLine::NOTICE;
            view.set("notice", notice);
            if(notice) view.set("direction", message.incoming_ ? "Incoming" : "Outgoing");
            const auto action = notice ? std::nullopt : ircActionText(message.message_);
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

        struct MembershipView
        {
            std::string status_;
            const char *leaveLabel_;
            bool canLeave_;
            bool canRejoin_;
            bool joinRetry_;
        };

        MembershipView membershipView(const User::MembershipInfo &membership)
        {
            using State = User::MembershipInfo;
            const auto state = membership.state_;
            const bool joinedOrStopped = state == State::Joined || state == State::Stopped;
            return {membershipStatusText(membership), joinedOrStopped ? "Leave channel" : "Cancel join",
                joinedOrStopped || state == State::Joining || state == State::Refused,
                state == State::Archived, state == State::Refused};
        }

        void writeTopic(rapidjson::Writer<rapidjson::StringBuffer> &json, const User::TopicInfo &topic)
        {
            json.StartObject();
            json.Key("state"); json.String(topicState(topic));
            json.Key("text");
            if(topic.text_) json.String(*topic.text_); else json.Null();
            json.Key("revision"); json.String(std::to_string(topic.revision_));
            json.EndObject();
        }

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
            const auto &record = conversation->record_;
            const auto &channel = record.target_;
            const auto selector = request.queries_.contains("conversation") ? std::optional(record.id_) : std::nullopt;
            const auto latestUrl = historyUrl(selector);
            int64_t beforeId = 0, messageId = 0;
            if(!onlyParameters(request.queries_, {"conversation", "before", "message"}) ||
                !positiveBoundary(request.queries_, "before", beforeId) || !positiveBoundary(request.queries_, "message", messageId) ||
                (messageId && (!selector || beforeId)))
            {
                feedbackResponse(response, templates, 400, "This history link is invalid.", latestUrl, "Refresh to latest"); return;
            }
            // Capture durable progress before rendering so WSS can continue from the HTTPS message boundary.
            const auto initialRevision = user->archive().submissionChanges(server.name_, record.id_, 0, 0).revision_;
            const bool earlier = beforeId || messageId;
            constexpr auto historyView = HistoryView::MessagesAndNotices;
            const auto latest = earlier ? user->archive().readRecentMessages(server.name_, record.id_, 1, historyView) : std::vector<LogLine>{};
            // One extra matching row determines whether an earlier page exists.
            constexpr size_t pageSize = 100;
            std::vector<LogLine> messages;
            bool hasEarlier;
            if(messageId)
            {
                auto passage = user->archive().readMessageContext(server.name_, record.id_, messageId, pageSize / 2, pageSize / 2, historyView);
                if(!passage)
                {
                    feedbackResponse(response, templates, 404, "Message not found in this conversation.", latestUrl, "Refresh to latest"); return;
                }
                messages = std::move(*passage);
                hasEarlier = messages.size() > pageSize / 2 && messages[pageSize / 2].id_ == messageId;
            }
            else
            {
                messages = beforeId ? user->archive().readEarlierMessages(server.name_, record.id_, beforeId, pageSize + 1, historyView) :
                    user->archive().readRecentMessages(server.name_, record.id_, pageSize + 1, historyView);
                hasEarlier = messages.size() > pageSize;
            }
            if(hasEarlier) messages.erase(messages.begin());
            const auto cursor = earlier ? (latest.empty() ? 0 : latest.back().id_) : (messages.empty() ? 0 : messages.back().id_);
            auto view = channelListData(*user, context);
            // Keep selected-channel fields out of the navigation partial's parent scope.
            auto selected = serverIdentityData(server, context);
            selected.set("user_id", context.userId());
            selected.set("conversation_id", std::to_string(record.id_));
            selected.set("conversation_target", channel);
            selected.set("conversation_kind", record.kind_ == ConversationKind::Channel ? "channel" : "peer");
            selected.set("is_channel", record.kind_ == ConversationKind::Channel);
            selected.set("is_peer", record.kind_ == ConversationKind::Peer);
            selected.set("latest_url", latestUrl);
            selected.set("collection_cursor", "0");
            if(record.kind_ == ConversationKind::Channel)
            {
                const auto state = user->conversationState(server.name_, record.id_);
                const auto membership = membershipView(state.membership_);
                selected.set("membership_status", membership.status_);
                selected.set("membership_revision", state.membershipRevision_);
                selected.set("can_leave", membership.canLeave_);
                selected.set("leave_label", membership.leaveLabel_);
                selected.set("can_rejoin", membership.canRejoin_);
                const auto &topic = state.topic_;
                selected.set("topic_state", topicState(topic));
                selected.set("topic_revision", std::to_string(topic.revision_));
                selected.set("topic_status", topicStatusText(topic));
                selected.set("has_topic", topic.text_.has_value());
                if(topic.text_) selected.set("topic_text", topic.text_->empty() ? "No topic is set." : *topic.text_);
                const auto collection = user->collectionInfo(server.name_, record.id_);
                selected.set("collection_cursor", std::to_string(collection.gaps_.empty() ? 0 : collection.gaps_.back().id_));
                selected.set("collection_status", collectionStatusText(collection.state_));
                selected.set("has_gaps", !collection.gaps_.empty());
                TemplateData gaps(TemplateData::type::list);
                for(const auto &gap : collection.gaps_) gaps.push_back(collectionGapData(gap, selector));
                selected.set("gaps", gaps);
            }
            selected.set("empty", messages.empty());
            selected.set("empty_text", beforeId ? "No earlier messages." : "No messages have been received in this conversation yet.");
            selected.set("cursor", std::to_string(cursor));
            selected.set("revision", std::to_string(initialRevision));
            selected.set("earlier", earlier ? "true" : "false");
            selected.set("caption", messageId ? "Message in context" : beforeId ? "Earlier messages" : "Recent messages");
            TemplateData rows(TemplateData::type::list);
            for(const auto &message : messages) rows.push_back(historyRowData(message));
            selected.set("messages", rows);
            const auto attempts = user->recentSubmissions(server.name_, record.id_);
            selected.set("has_attempts", !attempts.empty());
            TemplateData recoveries(TemplateData::type::list);
            for(const auto &attempt : attempts)
            {
                TemplateData recovery("submission_id", attempt.id_);
                recovery.set("status", attempt.state_ == Submission::Unknown ? "Send outcome unknown" :
                    attempt.state_ == Submission::Failed ? "Send failed: " + attempt.error_ :
                    attempt.state_ == Submission::Pending ? "Sending…" : attempt.error_);
                const auto action = ircActionText(attempt.text_);
                recovery.set("text", action ? "/me" + std::string(*action) : attempt.text_);
                recoveries.push_back(recovery);
            }
            selected.set("attempts", recoveries);
            if(hasEarlier) selected.set("earlier_url", historyUrl(selector, messages.front().id_));
            view.set("conversation", selected);
            templateResponse(response, templates, 200, "history", view);
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
        }

        bool historyUpdates(const HttpRequest &request, HttpResponse &response, const WebTemplates &templates)
        {
            if(!allowMethod(request, response, templates, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                jsonErrorResponse(response, 401, "Sign in to continue."); return true;
            }
            int64_t after = 0, revision = 0, collectionAfter = 0, knownThrough = 0, knownServers = 0;
            std::string pending;
            bool valid = request.queries_.contains("after") && request.queries_.contains("revision") &&
                onlyParameters(request.queries_, {"conversation", "after", "revision", "collection_after", "pending", "known_through", "known_servers"}) &&
                knownBoundary(request.queries_, "known_through", knownThrough) &&
                knownBoundary(request.queries_, "known_servers", knownServers);
            for(const auto &[key, value] : request.queries_)
            {
                if(key == "conversation" || key == "known_through" || key == "known_servers") continue;
                if(key == "pending") { pending = value; valid = valid && Submission::validId(value); }
                else if(key == "after" || key == "revision" || key == "collection_after")
                {
                    auto &number = key == "after" ? after : key == "revision" ? revision : collectionAfter;
                    valid = valid && knownBoundary(request.queries_, key, number);
                }
                else valid = false;
            }
            if(!valid)
            {
                jsonErrorResponse(response, 400, "Invalid history cursor."); return true;
            }
            try
            {
                auto user = Users::instance().user(context.userId());
                const auto conversation = resolveJsonConversation(*user, request.queries_, response);
                if(!conversation) return true;
                const auto &server = conversation->server_;
                const auto &record = conversation->record_;
                const auto &channel = record.target_;
                constexpr size_t pageSize = 100;
                auto messages = user->archive().readLaterMessages(server.name_, record.id_, after, pageSize + 1);
                const auto more = messages.size() > pageSize;
                if(more) messages.pop_back();
                auto changes = user->submissionChanges(server.name_, record.id_, revision, pageSize);
                const auto pendingResult = pending.empty() ? std::optional<Submission>{} : user->submission(server.name_, record.id_, pending);
                if(pendingResult)
                {
                    auto found = std::ranges::find(changes.submissions_, pending, &Submission::id_);
                    if(found == changes.submissions_.end()) changes.submissions_.push_back(*pendingResult);
                    else *found = *pendingResult;
                }
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                json.Key("conversation"); json.String(std::to_string(conversation->record_.id_));
                writeUnreadSnapshot(json, *user, context, user->archive().unreadState(0), knownThrough, templates);
                writeServerNames(json, *user, context, templates, knownServers);
                if(record.kind_ == ConversationKind::Channel) { json.Key("topic"); writeTopic(json, user->topicInfo(server.name_, channel)); }
                json.Key("messages"); json.StartArray();
                for(const auto &message : messages)
                {
                    json.StartObject(); json.Key("id"); json.String(std::to_string(message.id_));
                    json.Key("html"); json.String(templates.render("history_row", historyRowData(message))); json.EndObject();
                }
                json.EndArray();
                json.Key("cursor"); json.String(std::to_string(messages.empty() ? after : messages.back().id_));
                json.Key("more"); json.Bool(more);
                json.Key("revision"); json.String(std::to_string(changes.revision_));
                json.Key("attempts_more"); json.Bool(changes.more_);
                json.Key("attempts"); json.StartArray();
                for(const auto &attempt : changes.submissions_)
                { json.StartObject(); attempt.writeResult(json); json.EndObject(); }
                json.EndArray();
                json.Key("pending_missing"); json.Bool(!pending.empty() && !pendingResult);
                json.Key("available"); json.Bool(user->sendAvailable(server.name_, record.id_));
                json.Key("feedback"); json.String(user->sendFeedback(server.name_, record.id_));
                if(record.kind_ == ConversationKind::Channel)
                {
                    const auto membership = membershipView(user->membershipInfo(server.name_, channel));
                    json.Key("membership_status"); json.String(membership.status_);
                    json.Key("join_retry"); json.Bool(membership.joinRetry_);
                    json.Key("can_leave"); json.Bool(membership.canLeave_);
                    json.Key("leave_label"); json.String(membership.leaveLabel_);
                    json.Key("can_rejoin"); json.Bool(membership.canRejoin_);
                    const auto collection = user->collectionInfo(server.name_, record.id_, collectionAfter);
                    json.Key("collection_status"); json.String(collectionStatusText(collection.state_));
                    json.Key("gaps"); json.StartArray();
                    for(const auto &gap : collection.gaps_)
                    {
                        json.StartObject(); json.Key("id"); json.String(std::to_string(gap.id_));
                        json.Key("html"); json.String(templates.render("collection_gap", collectionGapData(gap,
                            request.queries_.contains("conversation") ? std::optional(conversation->record_.id_) : std::nullopt)));
                        json.EndObject();
                    }
                    json.EndArray();
                    json.Key("collection_cursor"); json.String(std::to_string(collection.gaps_.empty() ? collectionAfter : collection.gaps_.back().id_));
                    json.Key("collection_more"); json.Bool(collection.more_);
                }
                json.Key("error"); json.String(""); json.EndObject();
                jsonResponse(response, 200, {buffer.GetString(), buffer.GetSize()});
            }
            catch(const std::exception &)
            { jsonErrorResponse(response, 503, "Live history is temporarily unavailable."); }
            return true;
        }
    }

    void registerHistoryRoutes(HttpServer &server, const WebTemplates &templates)
    {
        server.registerResourceProcessor("/updates",
            [&templates](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            { return historyUpdates(request, response, templates); });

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
