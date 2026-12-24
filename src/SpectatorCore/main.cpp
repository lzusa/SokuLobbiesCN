// Linux spectator data plane. No HTTP, DNS or lobby JSON on the UDP thread.
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <zlib.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <deque>

using Bytes = std::vector<unsigned char>;
using Clock = std::chrono::steady_clock;
static double now() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }
static volatile sig_atomic_t running = 1;
static void stop(int) { running = 0; }
static uint16_t le16(const unsigned char *p) { return uint16_t(p[0] | (unsigned(p[1]) << 8)); }
static uint32_t le32(const unsigned char *p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
static void put(Bytes &b, uint64_t n, unsigned size) { for (unsigned i=0;i<size;++i) b.push_back(static_cast<unsigned char>(n >> (8*i))); }
static Bytes chain(uint32_t n) { Bytes b{4}; put(b,n,4); return b; }
static bool init(const Bytes &b) { return b.size() >= 26 && b[0] == 5 && b.size() == 25U + le16(&b[21]); }
struct Reader {
    const Bytes &b; size_t i=0;
    uint64_t get(unsigned n) { if (n>8 || i+n>b.size()) throw std::runtime_error("short IPC"); uint64_t v=0; for(unsigned j=0;j<n;++j) v |= uint64_t(b[i++]) << (8*j); return v; }
    Bytes take(size_t n) { if(i+n>b.size()) throw std::runtime_error("short IPC"); Bytes r(b.begin()+static_cast<ptrdiff_t>(i),b.begin()+static_cast<ptrdiff_t>(i+n)); i+=n; return r; }
};
struct Endpoint {
    sockaddr_storage a{}; socklen_t length=0;
    int family() const { return a.ss_family; }
    uint16_t port() const { return family()==AF_INET ? ntohs(reinterpret_cast<const sockaddr_in*>(&a)->sin_port) : ntohs(reinterpret_cast<const sockaddr_in6*>(&a)->sin6_port); }
    std::string ip() const { char b[INET6_ADDRSTRLEN]{}; const void *p=family()==AF_INET ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(&a)->sin_addr) : static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(&a)->sin6_addr); inet_ntop(family(),p,b,sizeof b); return b; }
    std::string key() const { return ip()+":"+std::to_string(port()); }
    bool operator==(const Endpoint &e) const { return family()==e.family() && port()==e.port() && ip()==e.ip(); }
    bool operator!=(const Endpoint &e) const { return !(*this==e); }
    bool valid(bool local) const {
        if(!port()) return false;
        if(family()==AF_INET) {
            uint32_t v=ntohl(reinterpret_cast<const sockaddr_in*>(&a)->sin_addr.s_addr);
            if(!v || v>=0xe0000000U) return false;
            return local || !((v>>24)==0 || (v>>24)==10 || (v>>24)==127 || (v>>16)==0xa9fe || (v>>20)==0xac1 || (v>>16)==0xc0a8 || (v>>22)==0x191);
        }
        if(family()!=AF_INET6) return false;
        const auto &v=reinterpret_cast<const sockaddr_in6*>(&a)->sin6_addr;
        if(IN6_IS_ADDR_UNSPECIFIED(&v) || IN6_IS_ADDR_MULTICAST(&v) || IN6_IS_ADDR_V4MAPPED(&v)) return false;
        return local || (!IN6_IS_ADDR_LOOPBACK(&v) && !IN6_IS_ADDR_LINKLOCAL(&v) && (v.s6_addr[0]&0xe0)==0x20);
    }
    static Endpoint make(const std::string &host, uint16_t port) {
        Endpoint e; sockaddr_in v4{}; v4.sin_family=AF_INET; v4.sin_port=htons(port);
        if(inet_pton(AF_INET,host.c_str(),&v4.sin_addr)==1) { memcpy(&e.a,&v4,sizeof v4); e.length=sizeof v4; return e; }
        sockaddr_in6 v6{}; v6.sin6_family=AF_INET6; v6.sin6_port=htons(port);
        if(inet_pton(AF_INET6,host.c_str(),&v6.sin6_addr)!=1) throw std::runtime_error("invalid IP");
        memcpy(&e.a,&v6,sizeof v6); e.length=sizeof v6; return e;
    }
};
static void endpoint(Bytes &b,const Endpoint &e) {
    b.push_back(e.family()==AF_INET ? 4 : e.family()==AF_INET6 ? 6 : 0);
    std::array<unsigned char,16> raw{};
    if(e.family()==AF_INET) memcpy(raw.data(),&reinterpret_cast<const sockaddr_in*>(&e.a)->sin_addr,4);
    if(e.family()==AF_INET6) memcpy(raw.data(),&reinterpret_cast<const sockaddr_in6*>(&e.a)->sin6_addr,16);
    b.insert(b.end(),raw.begin(),raw.end()); put(b,e.length ? e.port():0,2);
}
static Endpoint endpoint(Reader &r) {
    auto f=r.get(1); auto raw=r.take(16); auto p=uint16_t(r.get(2)); char host[INET6_ADDRSTRLEN]{};
    if(f!=4 && f!=6) throw std::runtime_error("invalid endpoint family");
    inet_ntop(f==4?AF_INET:AF_INET6,raw.data(),host,sizeof host); return Endpoint::make(host,p);
}
static Bytes wire(const Endpoint &e) {
    if(e.family()!=AF_INET) throw std::runtime_error("IPv6 in native sockaddr");
    Bytes b(16); b[0]=2; b[2]=static_cast<unsigned char>(e.port()>>8); b[3]=static_cast<unsigned char>(e.port());
    memcpy(b.data()+4,&reinterpret_cast<const sockaddr_in*>(&e.a)->sin_addr,4); return b;
}
static Endpoint unwire(const Bytes &b,size_t offset) {
    if(offset+16>b.size() || b[offset]!=2 || b[offset+1]) return {};
    char ip[INET_ADDRSTRLEN]{}; inet_ntop(AF_INET,b.data()+offset+4,ip,sizeof ip);
    return Endpoint::make(ip,uint16_t((unsigned(b[offset+2])<<8)|b[offset+3]));
}
static Bytes hello(const Endpoint &target,const Endpoint *parent=nullptr) {
    Bytes b{1}; auto p=wire(parent?*parent:target), q=wire(target);
    b.insert(b.end(),p.begin(),p.end()); b.insert(b.end(),q.begin(),q.end()); b.resize(37); return b;
}
enum class Kind { Control, Client, Root, VirtualPlayer, Leaf, Up4, Up6 };
struct Registration { int fd; Kind kind; uint64_t game; double opened; };
struct Child { Endpoint peer; int fd; double last; uint32_t capacity=4; bool request=false; uint32_t frame=0; unsigned char match=0; };
struct Game {
    uint64_t id=0, generation=0; std::array<unsigned char,16> guid{};
    int root=-1, virtualPlayer=-1, leaf=-1, up4=-1, up6=-1;
    uint16_t port=0, playerPort=0, leafPort=0;
    std::vector<Endpoint> candidates, configuredCandidates; size_t candidate=0; Endpoint target, assistedParent;
    int state=0; // 0 HELLO, 1 INIT, 2 WATCH, 3 CLOSED
    bool allowed=true, verified=false, haveMatch=false, retiring=false;
    unsigned redirects=0; double deadline=0, candidateDeadline=0, nextSend=0, parentLast=0, nextChain=0, nextReplay=0, nextPunch=0, lastSync=0;
    Bytes success, matchData; uint32_t frame=0; unsigned char match=0, chars[2]={255,255}; uint16_t scores[2]={65535,65535};
    Bytes archiveKey; uint64_t archiveMatch=0, archivedMatch=0;
    uint32_t replayFrontier=0, replayEnd=0;
    double nextReplayBackfill=0, replayLastDelivery=0;
    bool replayDelivered=false;
    std::map<std::string,Child> children; std::set<std::string> konniReplay;
};
class Core {
    int ep=-1, control=-1; uint64_t token=0, generation=0;
    std::map<uint64_t,Registration> registrations; std::map<int,uint64_t> fdTokens;
    std::map<uint64_t,std::unique_ptr<Game>> games;
    std::set<std::string> trusted; Endpoint mapRelay;
    std::string publicIp, bindIp, ipcPath; uint16_t first,last; bool allowPrivate;
    uint64_t rx=0,tx=0,dropped=0,rxBytes=0,txBytes=0;
    double nextTick=0;
    uint64_t archiveBoot=0, archiveSequence=0, archiveLost=0;
    std::deque<std::pair<uint64_t,Bytes>> archiveEvents;
    int replayOutput=-1;
    sockaddr_un replayDestination{};
    unsigned replaySampleEvery;
    // Two input words per frame, with room for two hours at 62 FPS.
    static constexpr uint32_t maxReplayWords=2*62*60*60*2;
    bool recordReplay(const Game &g) const {
        return replayOutput>=0 && g.haveMatch &&
            (g.generation+g.archiveMatch)%replaySampleEvery==0;
    }
    void exportReplay(Game &g, const unsigned char *data, size_t size, uint32_t start, uint32_t end) {
        if(!recordReplay(g) || end>maxReplayWords || g.matchData.size()>100 || data[9]%2) return;
        const auto announced=le32(data+4);
        if(announced>maxReplayWords) return;
        if(g.replayDelivered && std::max(announced,end)<=g.replayEnd) return;
        const uint32_t pairEnd=(end+1)&~1U;
        const uint32_t pairStart=(start+1)&~1U;
        if(announced || g.replayEnd) g.replayEnd=std::max({g.replayEnd,announced,end});
        if(pairEnd<=g.replayFrontier && !announced && !g.replayEnd) return;
        Bytes packet;
        put(packet,archiveBoot,8); put(packet,g.id,8); put(packet,g.generation,8); put(packet,g.archiveMatch,8);
        put(packet,g.matchData.size(),2); packet.insert(packet.end(),g.matchData.begin(),g.matchData.end());
        put(packet,g.replayEnd,4); packet.insert(packet.end(),data,data+size);
        if(sendto(replayOutput,packet.data(),packet.size(),MSG_DONTWAIT|MSG_NOSIGNAL,
                  reinterpret_cast<const sockaddr*>(&replayDestination),sizeof replayDestination)==
                  static_cast<ssize_t>(packet.size())) {
            g.replayLastDelivery=now();
            if(pairStart<=g.replayFrontier && data[9]) g.replayFrontier=std::max(g.replayFrontier,pairEnd);
            g.replayDelivered=g.replayEnd && g.replayFrontier>=g.replayEnd;
        }
    }
    void archive(Game &g) {
        if(g.archivedMatch==g.archiveMatch || !g.archiveMatch || g.success.size()<81) return;
        Bytes e; put(e,++archiveSequence,8); put(e,g.id,8); put(e,g.generation,8); put(e,g.archiveMatch,8);
        put(e,static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()),8);
        put(e,g.matchData.size(),2); e.insert(e.end(),g.matchData.begin(),g.matchData.end());
        put(e,g.success.size(),2); e.insert(e.end(),g.success.begin(),g.success.end());
        if(archiveEvents.size()>=2048) { archiveEvents.pop_front(); ++archiveLost; std::cerr<<"archive event overflow lost="<<archiveLost<<std::endl; }
        archiveEvents.emplace_back(archiveSequence,std::move(e)); g.archivedMatch=g.archiveMatch;
    }
    void add(int fd,Kind kind,uint64_t game=0) {
        epoll_event e{}; e.events=EPOLLIN; e.data.u64=++token;
        if(epoll_ctl(ep,EPOLL_CTL_ADD,fd,&e)<0) { ::close(fd); throw std::runtime_error("epoll add"); }
        registrations.emplace(token,Registration{fd,kind,game,now()}); fdTokens.emplace(fd,token);
    }
    void closeFd(int &fd) {
        if(fd<0) return;
        epoll_ctl(ep,EPOLL_CTL_DEL,fd,nullptr); registrations.erase(fdTokens[fd]); fdTokens.erase(fd); ::close(fd); fd=-1;
    }
    int udp(int family,uint16_t port,Kind kind,uint64_t id) {
        int fd=socket(family,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
        if(fd<0) return -1;
        if(family==AF_INET6) { int one=1; setsockopt(fd,IPPROTO_IPV6,IPV6_V6ONLY,&one,sizeof one); }
        auto addr=Endpoint::make(family==AF_INET?bindIp:"::",port);
        if(bind(fd,reinterpret_cast<const sockaddr*>(&addr.a),addr.length)<0) { ::close(fd); return -1; }
        add(fd,kind,id); return fd;
    }
    int listener(uint16_t &port,Kind kind,uint64_t id) {
        for(unsigned p=first;p<=last;++p) { int fd=udp(AF_INET,uint16_t(p),kind,id); if(fd>=0) { port=uint16_t(p); return fd; } }
        return -1;
    }
    void send(int fd,const Endpoint &peer,const Bytes &data) {
        if(fd<0 || !peer.length || data.empty()) return;
        auto n=sendto(fd,data.data(),data.size(),MSG_DONTWAIT|MSG_NOSIGNAL,reinterpret_cast<const sockaddr*>(&peer.a),peer.length);
        if(n==static_cast<ssize_t>(data.size())) { ++tx; txBytes+=data.size(); } else ++dropped;
    }
    int upstream(const Game &g) const { return g.target.family()==AF_INET6 ? g.up6:g.up4; }
    bool konni(const Endpoint &e) const { return trusted.count(e.ip())!=0; }
    static std::string childKey(int fd,const Endpoint &p) { return std::to_string(fd)+"/"+p.key(); }
    Endpoint local(uint16_t port) const { return Endpoint::make(publicIp,port); }
    bool ownEndpoint(const Game &g,const Endpoint &e) const {
        if(e.ip()!=publicIp && e.ip()!=bindIp && e.ip()!="127.0.0.1" && e.ip()!="::1") return false;
        for(int fd:{g.root,g.virtualPlayer,g.leaf,g.up4,g.up6}) {
            if(fd<0) continue;
            Endpoint address; address.length=sizeof address.a;
            if(getsockname(fd,reinterpret_cast<sockaddr*>(&address.a),&address.length)==0 && e.family()==address.family() && e.port()==address.port()) return true;
        }
        return false;
    }
    void redirect(int fd,const Endpoint &peer,const Endpoint &target) {
        Bytes b{8,1,0,0,0}; auto w=wire(target); b.insert(b.end(),w.begin(),w.end()); b.resize(69); send(fd,peer,b);
    }
    void closeGame(Game &g) {
        if(g.state!=3) {
            if(g.state==2) send(upstream(g),g.target,Bytes{11});
            for(auto &item:g.children) send(item.second.fd,item.second.peer,Bytes{11});
            std::cout<<"session closed id="<<g.id<<" generation="<<g.generation<<std::endl;
        }
        g.state=3; g.verified=false; g.children.clear();
    }
    void destroy(Game &g) { closeGame(g); closeFd(g.root); closeFd(g.virtualPlayer); closeFd(g.leaf); closeFd(g.up4); closeFd(g.up6); }
    std::unique_ptr<Game> create(uint64_t id,const std::array<unsigned char,16> &guid,const std::vector<Endpoint> &targets) {
        auto g=std::make_unique<Game>(); g->id=id; g->guid=guid; g->candidates=g->configuredCandidates=targets; g->target=targets.at(0);
        g->generation=++generation; g->lastSync=now(); g->deadline=now()+25; g->candidateDeadline=now()+4.5; g->parentLast=now();
        try {
            g->root=listener(g->port,Kind::Root,id); g->virtualPlayer=listener(g->playerPort,Kind::VirtualPlayer,id); g->leaf=listener(g->leafPort,Kind::Leaf,id);
            g->up4=udp(AF_INET,0,Kind::Up4,id); g->up6=udp(AF_INET6,0,Kind::Up6,id);
            if(g->root<0 || g->virtualPlayer<0 || g->leaf<0 || g->up4<0 || g->up6<0) throw std::runtime_error("UDP resource limit");
        } catch(...) { destroy(*g); throw; }
        std::cout<<"session start id="<<id<<" port="<<g->port<<" target="<<g->target.key()<<std::endl; return g;
    }
    void replay(Game &g,const Bytes &b) {
        bool matchPacket=false, replayPacket=false; uint32_t start=0,end=0; unsigned char mid=0;
        if(b.size()>=19 && b[0]==13 && b[1]==4) {
            size_t at=2; unsigned char chars[2]{}; uint16_t scores[2]{}; Bytes archiveKey=b;
            for(unsigned i=0;i<2;++i) { if(at+5>b.size() || b[at]>=20) return; chars[i]=b[at]; scores[i]=b[at+2]>=5 ? uint16_t(b[at+2]-5):65535; archiveKey[at+2]=0; at+=5+size_t(b[at+3])*2; }
            if(at+7>b.size()) return;
            if(archiveKey!=g.archiveKey) {
                g.archiveKey=std::move(archiveKey); ++g.archiveMatch;
                g.replayFrontier=g.replayEnd=0; g.nextReplayBackfill=g.replayLastDelivery=0;
                g.replayDelivered=false;
            }
            if(g.match!=b[at+6]) { g.match=b[at+6]; g.frame=0; }
            g.chars[0]=chars[0]; g.chars[1]=chars[1]; g.scores[0]=scores[0]; g.scores[1]=scores[1];
            g.matchData=b; g.haveMatch=true; matchPacket=true;
        } else if(b.size()>=4 && b[0]==13 && b[1]==9 && size_t(b[2])==b.size()-3) {
            std::array<unsigned char,257> out{}; z_stream stream{};
            stream.next_in=const_cast<unsigned char*>(b.data()+3); stream.avail_in=static_cast<uInt>(b.size()-3);
            stream.next_out=out.data(); stream.avail_out=static_cast<uInt>(out.size());
            if(inflateInit(&stream)!=Z_OK) return;
            int result=inflate(&stream,Z_FINISH); bool valid=result==Z_STREAM_END && stream.avail_in==0 && stream.total_out>=10 && stream.total_out<=256 && out[9]<=100 && stream.total_out==10U+unsigned(out[9])*2;
            const auto decodedSize=stream.total_out;
            inflateEnd(&stream); if(!valid) return;
            end=le32(out.data()); mid=out[8]; if(end<out[9]) return; start=end-out[9]; replayPacket=true;
            if(g.haveMatch && mid==g.match) exportReplay(g,out.data(),decodedSize,start,end);
            if(g.haveMatch && mid==g.match && out[9] && end) { g.frame=std::max(g.frame,end); if(!g.verified) std::cout<<"session verified id="<<g.id<<std::endl; g.verified=true; archive(g); }
        } else if(b[0]==13) return;
        if(b.size()==5 && b[0]==0x21) { g.scores[0]=le16(b.data()+1); g.scores[1]=le16(b.data()+3); }
        for(auto &item:g.children) {
            auto &c=item.second;
            if(b[0]==13) {
                if(!c.request) continue;
                if(matchPacket) { if(c.match==g.match && c.frame!=UINT32_MAX) continue; }
                else if(!replayPacket || (c.frame!=UINT32_MAX && (c.match!=mid || c.frame<start || c.frame>end))) continue;
                if(!(matchPacket && c.frame==UINT32_MAX)) c.request=false;
            }
            send(c.fd,c.peer,b);
            if(replayPacket && konni(c.peer) && g.konniReplay.size()<32) g.konniReplay.insert(c.peer.key());
        }
    }
    void child(Game &g,int fd,const Endpoint &peer,const Bytes &b) {
        // A LAN/loopback viewer is safe: replies go only to its observed source.
        // Private *upstream targets* still require the explicit lab flag.
        if(!g.verified || g.state!=2 || !peer.valid(true)) { ++dropped; return; }
        std::string key=childKey(fd,peer); auto it=g.children.find(key);
        if(b.size()==37 && b[0]==1) {
            auto firstPeer=unwire(b,1), second=unwire(b,17);
            if(firstPeer.length && firstPeer==second) send(fd,peer,Bytes{3});
            else if(second.length && peer.family()==AF_INET) {
                for(const auto &item:g.children) if(item.second.peer==second) { Bytes p{2}; auto w=wire(peer); p.insert(p.end(),w.begin(),w.end()); p.resize(21); send(item.second.fd,second,p); break; }
            }
            return;
        }
        if(b.size()==21 && b[0]==2) { auto target=unwire(b,1); for(const auto &item:g.children) if(item.second.peer==target) { send(item.second.fd,target,Bytes{3}); break; } return; }
        if(init(b)) {
            static const std::array<unsigned char,16> legacy{{0x64,0x73,0x65,0xd9,0xff,0xc4,0x6e,0x48,0x8d,0x7c,0xa1,0x92,0x31,0x34,0x72,0x95}};
            static const std::array<unsigned char,16> unlinked{{0x46,0xc9,0x67,0xc8,0xac,0xf2,0x44,0x4d,0xb8,0xb1,0xec,0xee,0xd4,0xd5,0x40,0x4a}};
            bool guid=std::equal(g.guid.begin(),g.guid.end(),b.begin()+1);
            bool known=std::equal(legacy.begin(),legacy.end(),b.begin()+1)||std::equal(unlinked.begin(),unlinked.end(),b.begin()+1);
            if(b[25]!=0 || (!guid && !(konni(peer)&&known))) return;
            if(it==g.children.end()) {
                if(g.children.size()>=4) { // Native peers follow this tree, never a game-state role rewrite.
                    for(const auto &item:g.children) if(item.second.peer.family()==AF_INET && item.second.capacity) { redirect(fd,peer,item.second.peer); return; }
                    send(fd,peer,Bytes{7,1,0,0,0}); return;
                }
                it=g.children.emplace(key,Child{peer,fd,now(),4,false,0,0}).first;
            }
            it->second.last=now(); send(fd,peer,g.success); return;
        }
        if(it==g.children.end()) return;
        auto &c=it->second; c.last=now();
        if(b.size()==1 && b[0]==11) { g.children.erase(it); return; }
        if(b.size()==5 && b[0]==4) c.capacity=std::min(le32(b.data()+1),65535U);
        if(b.size()==7 && b[0]==14 && b[1]==11) { c.request=true; c.frame=le32(b.data()+2); c.match=b[6]; send(upstream(g),g.target,b); }
    }
    void receive(Game &g,Kind kind,int fd,Endpoint peer,const Bytes &b) {
        if(b.empty() || b.size()>1023 || g.state==3) { ++dropped; return; }
        if(kind==Kind::Root || kind==Kind::VirtualPlayer) {
            if(!g.verified || g.state!=2 || !peer.valid(true)) return;
            if(kind==Kind::VirtualPlayer && !konni(peer)) return;
            if(b.size()==37 && b[0]==1) {
                auto a=unwire(b,1), dest=unwire(b,17);
                if(a.length && dest.length && a!=dest) {
                    if(dest==local(g.leafPort) || (konni(peer) && dest==local(g.playerPort))) send(g.leaf,peer,Bytes{3});
                    return;
                }
            } else if(!init(b)) return;
            redirect(fd,peer,local(kind==Kind::Root && konni(peer)?g.playerPort:g.leafPort)); return;
        }
        if(kind==Kind::Leaf) { child(g,fd,peer,b); return; }
        if(mapRelay.length && peer==mapRelay) {
            if(g.state>=2 || b.size()!=21 || b[0]!=0x36 || b[1]!=3 || b[2]>1) return;
            char ip[INET6_ADDRSTRLEN]{}; inet_ntop(AF_INET6,b.data()+3,ip,sizeof ip);
            auto actual=Endpoint::make(ip,uint16_t((unsigned(b[19])<<8)|b[20]));
            if(g.target.family()!=AF_INET6 || actual.ip()!=g.target.ip() || !actual.valid(allowPrivate)) return;
            g.target=actual; send(fd,actual,Bytes{0x36,0});
            if(!b[2]) { Bytes reply{0x36,2,1}; reply.insert(reply.end(),b.begin()+3,b.end()); send(fd,mapRelay,reply); }
            return;
        }
        if(g.state<2 && b.size()==21 && b[0]==2 &&
                (peer==g.target || (g.assistedParent.length && peer==g.assistedParent))) {
            auto childPeer=unwire(b,1);
            if(childPeer.length && childPeer.ip()==g.target.ip() && childPeer.valid(allowPrivate) && !ownEndpoint(g,childPeer)) send(g.up4,childPeer,Bytes{3});
            return;
        }
        // A punch response can legitimately adopt another port on the selected
        // IP, but ordinary game data must match the exact established endpoint.
        if(peer!=g.target) {
            if(g.state==0 && b.size()==1 && b[0]==3 && peer.ip()==g.target.ip()) g.target=peer;
            else { child(g,fd,peer,b); return; }
        }
        if(b.size()==37 && b[0]==1) { auto a=unwire(b,1), q=unwire(b,17); if(a.length && a==q) send(fd,peer,Bytes{3}); return; }
        if(b.size()==1 && b[0]==3 && g.state==0) { g.state=1; g.nextSend=0; g.candidateDeadline=std::min(g.deadline,now()+13); return; }
        if(g.state<2 && b.size()>=24 && b[0]==0x36 && b[1]==5) {
            char ip[INET6_ADDRSTRLEN]{}; inet_ntop(AF_INET6,b.data()+6,ip,sizeof ip);
            auto target=Endpoint::make(ip,uint16_t((unsigned(b[22])<<8)|b[23]));
            if(!target.valid(allowPrivate) || ownEndpoint(g,target) || ++g.redirects>8) { closeGame(g); return; }
            for(size_t candidate=g.candidate+1;candidate<g.candidates.size();++candidate) {
                if(g.candidates[candidate].family()!=AF_INET) continue;
                if(g.candidates.size()<8 && std::find(g.candidates.begin(),g.candidates.end(),target)==g.candidates.end()) g.candidates.push_back(target);
                g.candidate=candidate; g.target=g.candidates[candidate]; g.assistedParent={}; g.state=0; g.nextSend=0; g.candidateDeadline=std::min(g.deadline,now()+4.5); return;
            }
            g.target=target; g.assistedParent={}; g.state=1; g.nextSend=0; g.nextPunch=0; g.candidateDeadline=std::min(g.deadline,now()+13); return;
        }
        if(g.state<2 && b.size()==69 && b[0]==8) {
            if(++g.redirects>8) { closeGame(g); return; }
            Endpoint next;
            for(unsigned i=0;i<std::min(le32(b.data()+1),4U);++i) { auto e=unwire(b,5+i*16); if(e.length && e.valid(allowPrivate) && e!=g.target && !ownEndpoint(g,e)) { next=e; break; } }
            if(!next.length) { closeGame(g); return; }
            g.assistedParent=g.target.family()==AF_INET ? g.target : Endpoint{}; g.target=next; g.state=0; g.nextSend=0; g.candidateDeadline=std::min(g.deadline,now()+4.5); return;
        }
        if(g.state==1 && b.size()==81 && b[0]==6) { g.success=b; g.state=2; g.parentLast=now(); g.nextChain=g.nextReplay=0; return; }
        if(g.state<2 && b[0]==7) { if(b.size()==5 && le32(b.data()+1)==1) { g.state=1; g.nextSend=now()+1; } else closeGame(g); return; }
        if(g.state!=2) return;
        if(b.size()==1 && b[0]==11) { closeGame(g); return; }
        if(b.size()==5 && b[0]==4) { g.parentLast=now(); return; }
        if(b[0]==13 || b[0]==0x43 || b[0]==0x6b || (b[0]==0x21 && b.size()==5)) { g.parentLast=now(); replay(g,b); }
    }
    void tick(double t) {
        for(auto &item:games) {
            auto &g=*item.second;
            if(t-g.lastSync>15 || !g.allowed) { closeGame(g); continue; }
            if(g.state==3) continue;
            for(auto c=g.children.begin();c!=g.children.end();) { if(t-c->second.last>6) { send(c->second.fd,c->second.peer,Bytes{11}); c=g.children.erase(c); } else ++c; }
            if(g.state<2) {
                if(t>=g.deadline) { closeGame(g); continue; }
                if(t>=g.candidateDeadline) {
                    if(++g.candidate>=g.candidates.size()) { closeGame(g); continue; }
                    g.target=g.candidates[g.candidate]; g.assistedParent={}; g.state=0; g.nextSend=0; g.candidateDeadline=t+4.5;
                }
                if(t>=g.nextSend) {
                    if(g.state==0 && g.target.family()==AF_INET) { if(g.assistedParent.length) send(g.up4,g.assistedParent,hello(g.target,&g.assistedParent)); send(g.up4,g.target,hello(g.target)); }
                    else { g.state=1; Bytes b{5}; b.insert(b.end(),g.guid.begin(),g.guid.end()); b.resize(65); b[21]=40; send(upstream(g),g.target,b); }
                    g.nextSend=t+.128;
                }
                if(g.target.family()==AF_INET6 && mapRelay.length && t>=g.nextPunch) { Bytes b{0x36,2,0}; const auto &v=reinterpret_cast<const sockaddr_in6*>(&g.target.a)->sin6_addr; b.insert(b.end(),v.s6_addr,v.s6_addr+16); b.push_back(static_cast<unsigned char>(g.target.port()>>8)); b.push_back(static_cast<unsigned char>(g.target.port())); send(g.up6,mapRelay,b); g.nextPunch=t+1; }
            } else {
                if(t-g.parentLast>6) { closeGame(g); continue; }
                if(t>=g.nextChain) { uint32_t capacity=4-static_cast<uint32_t>(g.children.size()); for(const auto &c:g.children) capacity+=std::max(4U,c.second.capacity); auto b=chain(capacity); send(upstream(g),g.target,b); for(const auto &c:g.children) send(c.second.fd,c.second.peer,b); g.nextChain=t+.5; }
                if(t>=g.nextReplay) { Bytes b{14,11}; put(b,g.frame,4); b.push_back(g.match); send(upstream(g),g.target,b); g.nextReplay=t+.5; }
                if(recordReplay(g) && !g.replayDelivered && g.replayFrontier<std::max(g.frame,g.replayEnd) &&
                   t-g.replayLastDelivery<2 && t>=g.nextReplayBackfill) {
                    Bytes request{14,11}; put(request,g.replayFrontier,4); request.push_back(g.match);
                    send(upstream(g),g.target,request); g.nextReplayBackfill=t+.10;
                }
            }
        }
        std::vector<int> expired;
        for(const auto &r:registrations) if(r.second.kind==Kind::Client && t-r.second.opened>1) expired.push_back(r.second.fd);
        for(auto fd:expired) closeFd(fd);
    }
    Bytes status() const {
        Bytes b{0}; put(b,games.size(),2);
        for(const auto &item:games) {
            const auto &g=*item.second; put(b,g.id,8); put(b,g.port,2); b.push_back(static_cast<unsigned char>((g.verified && g.state==2?1:0)|(g.state==3?2:0)|(g.state==2?4:0)));
            b.push_back(g.chars[0]); b.push_back(g.chars[1]); put(b,g.scores[0],2); put(b,g.scores[1],2); put(b,g.frame,4); b.push_back(g.match);
            put(b,g.generation,8); put(b,g.success.size(),2); b.insert(b.end(),g.success.begin(),g.success.end()); endpoint(b,g.target);
            put(b,g.children.size(),1);
            put(b,std::count_if(g.children.begin(),g.children.end(),[this](const auto &c) { return konni(c.second.peer); }),1);
            put(b,g.konniReplay.size(),2);
            for(const auto &p:g.konniReplay) { auto colon=p.rfind(':'); endpoint(b,Endpoint::make(p.substr(0,colon),static_cast<uint16_t>(std::stoul(p.substr(colon+1))))); }
        }
        for(auto n:{rx,tx,dropped,rxBytes,txBytes}) put(b,n,8);
        return b;
    }
    Bytes command(const Bytes &b) {
        Reader r{b}; auto cmd=r.get(1);
        if(cmd==4) {
            auto boot=r.get(8), ack=r.get(8); if(r.i!=b.size()) throw std::runtime_error("trailing archive IPC");
            if(boot==archiveBoot) while(!archiveEvents.empty() && archiveEvents.front().first<=ack) archiveEvents.pop_front();
            Bytes out{0}; put(out,archiveBoot,8); put(out,archiveLost,8); put(out,std::min<size_t>(32,archiveEvents.size()),2);
            unsigned count=0; for(const auto &e:archiveEvents) { if(count++==32) break; put(out,e.second.size(),2); out.insert(out.end(),e.second.begin(),e.second.end()); }
            return out;
        }
        if(cmd==2) { if(r.i!=b.size()) throw std::runtime_error("trailing IPC"); return status(); }
        if(cmd==3) { auto count=r.get(1); if(count>16) throw std::runtime_error("trusted limit"); std::set<std::string> ips; for(unsigned i=0;i<count;++i) { auto e=endpoint(r); if(!e.valid(allowPrivate)) throw std::runtime_error("trusted IP"); ips.insert(e.ip()); } bool have=r.get(1)!=0; Endpoint relay; if(have) relay=endpoint(r); if(r.i!=b.size() || (have && (relay.family()!=AF_INET6 || !relay.valid(allowPrivate)))) throw std::runtime_error("relay config"); trusted=std::move(ips); mapRelay=relay; return Bytes{0}; }
        if(cmd!=1) throw std::runtime_error("unknown IPC command");
        struct Spec { uint64_t id; bool allowed; std::array<unsigned char,16> guid; std::vector<Endpoint> targets; };
        auto count=r.get(2); if(count>64) throw std::runtime_error("game limit"); std::vector<Spec> specs; std::set<uint64_t> ids;
        for(unsigned i=0;i<count;++i) {
            Spec s{}; s.id=r.get(8); s.allowed=r.get(1)!=0; auto raw=r.take(16); std::copy(raw.begin(),raw.end(),s.guid.begin());
            auto n=r.get(1); if(!n || n>6 || !ids.insert(s.id).second) throw std::runtime_error("candidate limit or duplicate ID");
            for(unsigned j=0;j<n;++j) { auto e=endpoint(r); if(!e.valid(allowPrivate)) throw std::runtime_error("unsafe target"); s.targets.push_back(e); }
            specs.push_back(std::move(s));
        }
        if(r.i!=b.size()) throw std::runtime_error("trailing IPC bytes");
        for(auto it=games.begin();it!=games.end();) { if(!ids.count(it->first)) { destroy(*it->second); it=games.erase(it); } else ++it; }
        for(const auto &s:specs) {
            auto it=games.find(s.id);
            if(it!=games.end() && (it->second->guid!=s.guid ||
                    (it->second->state==3 && it->second->configuredCandidates!=s.targets) ||
                    (!it->second->allowed && s.allowed))) { destroy(*it->second); games.erase(it); it=games.end(); }
            if(it!=games.end() && it->second->configuredCandidates!=s.targets) {
                // Optional 2P addresses can arrive after GameStart. They must
                // not tear down a proven parent or reset a live replay tree.
                auto &g=*it->second; g.configuredCandidates=s.targets;
                if(g.state<2) for(const auto &target:s.targets) {
                    if(g.candidates.size()<8 && std::find(g.candidates.begin(),g.candidates.end(),target)==g.candidates.end()) g.candidates.push_back(target);
                }
            }
            if(it==games.end()) { if(!s.allowed) continue; games.emplace(s.id,create(s.id,s.guid,s.targets)); }
            auto found=games.find(s.id); if(found!=games.end()) { found->second->allowed=s.allowed; found->second->lastSync=now(); if(!s.allowed) closeGame(*found->second); }
        }
        return status();
    }
    void handle(const Registration &reg) {
        if(reg.kind==Kind::Control) {
            for(unsigned i=0;i<8;++i) { int fd=accept4(reg.fd,nullptr,nullptr,SOCK_NONBLOCK|SOCK_CLOEXEC); if(fd<0) break; ucred cred{}; socklen_t len=sizeof cred; if(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&len)<0 || cred.uid!=geteuid() || registrations.size()>1024) { ::close(fd); continue; } add(fd,Kind::Client); }
            return;
        }
        if(reg.kind==Kind::Client) {
            Bytes b(131072); auto n=recv(reg.fd,b.data(),b.size(),MSG_DONTWAIT|MSG_TRUNC);
            if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) return;
            Bytes response;
            try { if(n<=0 || static_cast<size_t>(n)>b.size()) throw std::runtime_error("IPC size"); b.resize(static_cast<size_t>(n)); response=command(b); }
            catch(const std::exception &e) { response={1}; std::string msg=e.what(); response.insert(response.end(),msg.begin(),msg.end()); }
            ::send(reg.fd,response.data(),response.size(),MSG_DONTWAIT|MSG_NOSIGNAL); int fd=reg.fd; closeFd(fd); return;
        }
        auto it=games.find(reg.game); if(it==games.end()) return;
        constexpr unsigned Batch=32; std::array<std::array<unsigned char,1024>,Batch> buffers{}; std::array<sockaddr_storage,Batch> addresses{}; std::array<iovec,Batch> iov{}; std::array<mmsghdr,Batch> messages{};
        for(unsigned i=0;i<Batch;++i) { iov[i]={buffers[i].data(),buffers[i].size()}; messages[i].msg_hdr.msg_iov=&iov[i]; messages[i].msg_hdr.msg_iovlen=1; messages[i].msg_hdr.msg_name=&addresses[i]; messages[i].msg_hdr.msg_namelen=sizeof(sockaddr_storage); }
        int n=recvmmsg(reg.fd,messages.data(),Batch,MSG_DONTWAIT,nullptr);
        for(int i=0;i<n;++i) { ++rx; rxBytes+=messages[static_cast<size_t>(i)].msg_len; if(messages[static_cast<size_t>(i)].msg_len>1023 || (messages[static_cast<size_t>(i)].msg_hdr.msg_flags&MSG_TRUNC)) { ++dropped; continue; } Endpoint e; e.a=addresses[static_cast<size_t>(i)]; e.length=messages[static_cast<size_t>(i)].msg_hdr.msg_namelen; receive(*it->second,reg.kind,reg.fd,e,Bytes(buffers[static_cast<size_t>(i)].begin(),buffers[static_cast<size_t>(i)].begin()+messages[static_cast<size_t>(i)].msg_len)); }
    }
public:
    Core(std::string pub,std::string binding,std::string path,uint16_t begin,uint16_t end,bool localTargets,
         const std::string &replayPath,unsigned sampleEvery):publicIp(std::move(pub)),bindIp(std::move(binding)),
         ipcPath(std::move(path)),first(begin),last(end),allowPrivate(localTargets),replaySampleEvery(sampleEvery) {
        if(first>last || !first || ipcPath.size()>=sizeof(sockaddr_un::sun_path)) throw std::runtime_error("invalid ports or IPC path");
        if(replayPath.size()>=sizeof replayDestination.sun_path || replayPath==ipcPath || !sampleEvery)
            throw std::runtime_error("invalid replay configuration");
        auto pubEndpoint=Endpoint::make(publicIp,first); if(pubEndpoint.family()!=AF_INET) throw std::runtime_error("public IP must be IPv4");
        ep=epoll_create1(EPOLL_CLOEXEC); if(ep<0) throw std::runtime_error("epoll create");
        control=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0); if(control<0) throw std::runtime_error("control socket");
        sockaddr_un addr{}; addr.sun_family=AF_UNIX; memcpy(addr.sun_path,ipcPath.c_str(),ipcPath.size()+1);
        // Never unlink an unknown path or steal a running process's socket.
        if(bind(control,reinterpret_cast<sockaddr*>(&addr),sizeof addr)<0) throw std::runtime_error("IPC bind (path must not exist)");
        chmod(ipcPath.c_str(),0600); if(listen(control,16)<0) throw std::runtime_error("IPC listen"); add(control,Kind::Control);
        generation=static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        archiveBoot=generation;
        if(!replayPath.empty()) {
            replayDestination.sun_family=AF_UNIX;
            memcpy(replayDestination.sun_path,replayPath.c_str(),replayPath.size()+1);
            replayOutput=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
            if(replayOutput<0) std::cerr<<"replay archive socket unavailable"<<std::endl;
        }
    }
    ~Core() { for(auto &g:games) destroy(*g.second); while(!registrations.empty()) { int fd=registrations.begin()->second.fd; closeFd(fd); } if(replayOutput>=0) ::close(replayOutput); if(ep>=0) ::close(ep); unlink(ipcPath.c_str()); }
    void run() {
        std::cout<<"SokuSpectatorCore v1 IPC="<<ipcPath<<" UDP="<<first<<"-"<<last<<std::endl;
        std::array<epoll_event,128> events{};
        while(running) {
            int n=epoll_wait(ep,events.data(),static_cast<int>(events.size()),20);
            for(int i=0;i<n;++i) { auto it=registrations.find(events[static_cast<size_t>(i)].data.u64); if(it!=registrations.end()) { auto reg=it->second; handle(reg); } }
            double t=now(); if(t>=nextTick) { tick(t); nextTick=t+.05; }
        }
    }
};
int main(int argc,char **argv) {
    try {
        std::string pub="127.0.0.1",binding="0.0.0.0",path,replayPath;
        unsigned first=5000,last=5999,sampleEvery=1; bool local=false;
        for(int i=1;i<argc;++i) { std::string arg=argv[i]; if(arg=="--allow-private-targets") { local=true; continue; } if(i+1>=argc) throw std::runtime_error("missing argument"); std::string value=argv[++i]; if(arg=="--public-ip") pub=value; else if(arg=="--bind") binding=value; else if(arg=="--ipc") path=value; else if(arg=="--replay-ipc") replayPath=value; else if(arg=="--replay-sample-every") { auto n=std::stoul(value); if(!n || n>65535) throw std::runtime_error("invalid replay sample interval"); sampleEvery=static_cast<unsigned>(n); } else if(arg=="--first-port") first=static_cast<unsigned>(std::stoul(value)); else if(arg=="--last-port") last=static_cast<unsigned>(std::stoul(value)); else throw std::runtime_error("unknown argument"); }
        if(path.empty() || first>65535 || last>65535)
            throw std::runtime_error("usage: --ipc PATH [--public-ip IP --first-port N --last-port N --replay-ipc PATH --replay-sample-every N]");
        signal(SIGTERM,stop); signal(SIGINT,stop); signal(SIGPIPE,SIG_IGN);
        Core core(pub,binding,path,static_cast<uint16_t>(first),static_cast<uint16_t>(last),local,replayPath,sampleEvery); core.run(); return 0;
    } catch(const std::exception &e) { std::cerr<<"spectator core: "<<e.what()<<std::endl; return 1; }
}
