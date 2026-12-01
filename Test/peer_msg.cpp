#include "Common.h"
#include "IrcClient.cpp"
#include "User.h"
#include "Session.h"
#include "WebSocketServer.h"

namespace SudaGureum
{
    namespace
    {
        void require(bool value,const char *message) { if(!value) throw std::runtime_error(message); }
        class Silent : public spdlog::sinks::base_sink<std::mutex>
        { void sink_it_(const spdlog::details::log_msg &) override {} void flush_() override {} };
        class IrcSocket : public SocketBase
        {
        public:
            std::string current; std::vector<std::string> writes;
            std::function<void(const std::error_code &,size_t)> write;
            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
            void asyncConnect(asio::ip::tcp::resolver::results_type,std::function<void(const std::error_code &,asio::ip::tcp::endpoint)>) override
            { throw std::logic_error("No network allowed"); }
            void asyncReadSome(const asio::mutable_buffer &,std::function<void(const std::error_code &,size_t)>) override {}
            void asyncWrite(const asio::const_buffer &buffer,std::function<void(const std::error_code &,size_t)> done) override
            {
                require(!write,"Overlapping IRC writes");
                current.assign(static_cast<const char *>(buffer.data()),buffer.size());writes.push_back(current);write=std::move(done);
            }
            void asyncWrite(const asio::mutable_buffer &buffer,std::function<void(const std::error_code &,size_t)> done) override
            { asyncWrite(asio::const_buffer(buffer),std::move(done)); }
            std::error_code close() override { write={};return {}; }
            void complete() { const auto bytes=current.size();auto done=std::move(write);require(bool(done),"No IRC write");done({},bytes); }
        };
        class WebSocket : public BufferedWriterSocketBase
        {
        public:
            std::vector<std::vector<uint8_t>> frames;std::function<void(const std::error_code &,size_t)> write;
            void asyncHandshakeAsServer(std::function<void(const std::error_code &)>) override { throw std::logic_error("unused"); }
            void asyncConnect(asio::ip::tcp::resolver::results_type,std::function<void(const std::error_code &,asio::ip::tcp::endpoint)>) override
            { throw std::logic_error("No network allowed"); }
            void asyncReadSome(const asio::mutable_buffer &,std::function<void(const std::error_code &,size_t)>) override {}
            void asyncWrite(const asio::const_buffer &,std::function<void(const std::error_code &,size_t)>) override { throw std::logic_error("unused"); }
            void asyncWrite(const asio::mutable_buffer &,std::function<void(const std::error_code &,size_t)>) override { throw std::logic_error("unused"); }
            void asyncWrite(std::vector<uint8_t> data,std::function<void(const std::error_code &,size_t)> done) override
            { require(!write,"Overlapping WSS writes");frames.push_back(std::move(data));write=std::move(done); }
            std::error_code close() override { write={};return {}; }
            void release() { auto done=std::move(write);require(bool(done),"No WSS write");done({},1); }
        };
        rapidjson::Document decode(const std::vector<uint8_t> &frame)
        {
            const size_t offset=frame[1]==126?4:frame[1]==127?10:2;
            rapidjson::Document result;result.Parse(reinterpret_cast<const char *>(frame.data()+offset),frame.size()-offset);return result;
        }
    }
    spdlog::logger &Log::instance() { static spdlog::logger logger("peer-msg-test",std::make_shared<Silent>());return logger; }
    struct IrcClientTestAccess
    {
        static std::shared_ptr<IrcClient> create(IrcClientPool &pool,const std::shared_ptr<IrcSocket> &socket)
        {
            auto client=std::shared_ptr<IrcClient>(new IrcClient(pool,780));
            client->attempt_=std::make_shared<IrcClient::Attempt>(client->ioc_,nullptr,"local");
            client->attempt_->socket_=socket;client->attempt_->registered_=true;client->attempt_->labelsEnabled_=true;
            client->closed_=false;client->connected_=true;client->nickname_="Collector";
            client->updateConnection(IrcClient::ConnectionInfo::Connected);return client;
        }
        static void poll(const std::shared_ptr<IrcClient> &client) { client->ioc_.restart();client->ioc_.poll(); }
        static void settle(const std::shared_ptr<IrcClient> &client,const std::shared_ptr<IrcSocket> &socket)
        {
            const auto label=socket->current.substr(7,socket->current.find(' ')-7);
            socket->complete();
            IrcParser parser;
            parser.parse("@label="+label+" :Collector PRIVMSG MsgPeer :/literal  exact body\r\n",
                [&](const auto &message){client->procMessage(message);});
            socket->complete();
            parser.parse(":local PONG local :"+label+"\r\n",[&](const auto &message){client->procMessage(message);});
        }
    };
    struct WebSocketConnectionTestAccess
    {
        static void run()
        {
            IrcClientPool pool;UserServerInfo profile;
            profile.name_="server";profile.displayName_="Fixture";profile.host_="127.0.0.1";profile.port_=1;
            profile.encoding_="UTF-8";profile.nicknames_={"Collector"};profile.channels_={"#seed"};
            UserServerInfoSet profiles;profiles.insert(profile);Users::instance().load(pool,{"owner",profiles});
            const auto user=Users::instance().user("owner");auto ircSocket=std::make_shared<IrcSocket>();
            auto irc=IrcClientTestAccess::create(pool,ircSocket);
            {
                std::lock_guard<std::mutex> lock(user->serversLock_);
                user->servers_.modify(user->servers_.begin(),[&](auto &server){server.ircClient_=irc;});
                user->onIrcClientCreate(*irc);
            }
            asio::io_context context;const auto session=UserSessions::instance().alloc("owner");
            struct Browser { std::shared_ptr<WebSocketConnection> connection;std::shared_ptr<WebSocket> socket; };
            auto connect=[&]
            {
                auto socket=std::make_shared<WebSocket>();
                auto connection=std::shared_ptr<WebSocketConnection>(new WebSocketConnection(asio::make_strand(context),socket,session));
                connection->start({});return Browser{connection,socket};
            };
            auto drain=[&]{for(int i=0;i<4;++i){IrcClientTestAccess::poll(irc);context.restart();context.poll();}};
            auto release=[&](Browser &browser)
            {for(int i=0;browser.socket->write&&i<100;++i){browser.socket->release();drain();}require(!browser.socket->write,"Unbounded WSS queue");};
            auto request=[&](Browser &browser,const std::string &id,const std::string &operation,const std::string &params)
            {
                SudaGureumRequest value;value.valid_=true;value.id_=id;value.operation_=operation;value.parameters_="{\"params\":"+params+"}";
                browser.connection->dispatch(value);
            };
            auto response=[&](Browser &browser,const std::string &id)
            {
                for(auto i=browser.socket->frames.rbegin();i!=browser.socket->frames.rend();++i)
                {auto value=decode(*i);if(value.HasMember("id")&&value["id"].IsString()&&value["id"].GetString()==id)return value;}
                throw std::runtime_error("Missing Msg API response");
            };
            auto source=connect();const auto channel=user->servers().begin()->catalog_.channels_.front().id_;
            request(source,"source","conversation.open",std::format(R"({{"server":"server","conversation":"{}","generation":"source"}})",channel));drain();release(source);
            request(source,"resolve","peer.ensure",R"({"server":"server","generation":"source","nickname":"MsgPeer"})");drain();release(source);
            const auto result=response(source,"resolve");
            const std::string destination=result["data"]["conversation"].GetString();
            require(std::string_view(result["data"]["kind"].GetString())=="peer"&&ircSocket->writes.empty(),
                "Destination ensure sent IRC or returned wrong kind");
            const auto attempt=std::string(32,'a');
            // The UI stores this destination/attempt identity before its sole send.
            request(source,"send","submission.send",std::format(R"({{"server":"server","conversation":"{}","id":"{}","text":"/literal  exact body"}})",destination,attempt));
            drain();
            require(ircSocket->writes.size()==1&&ircSocket->current.ends_with("PRIVMSG MsgPeer :/literal  exact body\r\n"),
                "Cross-conversation send lost literal body or emitted another line");
            source.connection->stop();drain(); // The sender does not receive its WSS result.
            IrcClientTestAccess::settle(irc,ircSocket);drain();
            const auto privateWrites=std::ranges::count_if(ircSocket->writes,[](const auto &line){return line.find("PRIVMSG MsgPeer :")!=std::string::npos;});
            auto destinationView=connect();
            request(destinationView,"destination","conversation.open",std::format(R"({{"server":"server","conversation":"{}","generation":"destination"}})",destination));drain();release(destinationView);
            for(const auto *id:{"recover-one","recover-two"})
            {
                request(destinationView,id,"submission.get",std::format(R"({{"server":"server","conversation":"{}","id":"{}"}})",destination,attempt));
                drain();release(destinationView);
                auto saved=response(destinationView,id);
                require(saved.HasMember("data")&&std::string_view(saved["data"]["conversation"].GetString())==destination&&
                    std::string_view(saved["data"]["text"].GetString())=="/literal  exact body"&&
                    std::string_view(saved["data"]["state"].GetString())=="sent","Destination-scoped lookup lost the cross-view send");
            }
            require(std::ranges::count_if(ircSocket->writes,[](const auto &line){return line.find("PRIVMSG MsgPeer :")!=std::string::npos;})==privateWrites&&privateWrites==1,
                "Interrupted navigation recovery replayed the send");
            int64_t destinationId=0;std::from_chars(destination.data(),destination.data()+destination.size(),destinationId);
            require(user->archive().readRecentMessages("server",destinationId,10).size()==1&&
                user->archive().readRecentMessages("server",channel,10).empty()&&user->archive().unreadMentions(10).mentions_.empty(),
                "Msg text leaked into its source channel or mentions");
            destinationView.connection->stop();drain();
            std::cout<<"PASS: cross-view peer.ensure + one literal submission, lost WSS reply, saved-ID recovery and source isolation\n";
        }
    };
}
int main()
{
    if(std::filesystem::exists("Data/Archive.db")){std::cerr<<"Use a fresh disposable archive\n";return 1;}
    try{SudaGureum::WebSocketConnectionTestAccess::run();}
    catch(const std::exception &error){std::cerr<<error.what()<<'\n';return 1;}
}

