#include "input_tssrt.h"

#include <mist/auth.h>
#include <mist/defines.h>
#include <mist/downloader.h>
#include <mist/flv_tag.h>
#include <mist/http_parser.h>
#include <mist/mp4_generic.h>
#include <mist/procs.h>
#include <mist/socket_srt.h>
#include <mist/stream.h>
#include <mist/timing.h>
#include <mist/triggers.h>
#include <mist/ts_packet.h>
#include <mist/util.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <sys/stat.h>
#include <thread>

Util::Config *cfgPointer = NULL;
std::string baseStreamName;
Socket::SRTServer sSock;
bool rawMode = false;
int accMode = 0;

void (*oldSignal)(int, siginfo_t *,void *) = 0;

void signal_handler(int signum, siginfo_t *sigInfo, void *ignore){
  sSock.close();
  if (oldSignal){
    oldSignal(signum, sigInfo, ignore);
  }
}

namespace Mist{
  /// Constructor of TS Input
  /// \arg cfg Util::Config that contains all current configurations.
  InputTSSRT::InputTSSRT(Util::Config *cfg, Socket::SRTConnection s) : Input(cfg){
    rawIdx = INVALID_TRACK_ID;
    udpInit = 0;
    srtConn = 0;
    lastRawPacket = 0;
    bootMSOffsetCalculated = false;
    idleTimeout = 0;
    lastRecvMs = 0;
    lastTrackMs = 0;
    assembler.setLive();
    capa["name"] = "TSSRT";
    capa["desc"] = "This input allows for processing MPEG2-TS-based SRT streams using libsrt " SRT_VERSION_STRING ".";
    capa["source_match"].append("srt://*");
    // These can/may be set to always-on mode
    
    capa["source_prefill"] = "srt://";
    capa["source_syntax"] = "srt://[address]:[port][?PARAMETER=VALUE&PARAMETER=VALUE]";
    capa["source_help"] = "All available socket options to libSRT are available as parameter, look for 'TSSRT Push parameters' in the documentations. Example of the most popular parameters:\n ?streamid=streamname&latency=1000&passphrase=10characterpassphrase";

    capa["always_match"].append("srt://*");
    capa["incoming_push_url"] = "srt://$host:$port";
    capa["incoming_push_url_match"] = "srt://*";
    capa["priority"] = 9;
    capa["codecs"]["video"].append("H264");
    capa["codecs"]["video"].append("HEVC");
    capa["codecs"]["video"].append("MPEG2");
    capa["codecs"]["audio"].append("AAC");
    capa["codecs"]["audio"].append("MP3");
    capa["codecs"]["audio"].append("AC3");
    capa["codecs"]["audio"].append("MP2");
    capa["codecs"]["audio"].append("opus");
    capa["codecs"]["passthrough"].append("rawts");
    // Add configuration options, only if this is the main thread constructor, and not another instance in a thread
    if (!s.connected()) {
      JSON::Value option;
      option["arg"] = "integer";
      option["long"] = "buffer";
      option["short"] = "b";
      option["help"] = "DVR buffer time in ms";
      option["value"].append(50000);
      config->addOption("bufferTime", option);
      option.null();
      capa["optional"]["DVR"]["name"] = "Buffer time (ms)";
      capa["optional"]["DVR"]["help"] =
        "The target available buffer time for this live stream, in milliseconds. This is the time "
        "available to seek around in, and will automatically be extended to fit whole keyframes as "
        "well as the minimum duration needed for stable playback.";
      capa["optional"]["DVR"]["option"] = "--buffer";
      capa["optional"]["DVR"]["type"] = "uint";
      capa["optional"]["DVR"]["default"] = 50000;

      option["arg"] = "integer";
      option["long"] = "acceptable";
      option["short"] = "T";
      option["help"] = "Acceptable pushed streamids (0 = use streamid as wildcard, 1 = ignore all streamids, 2 = "
                       "disallow non-matching streamids)";
      option["value"].append(0);
      config->addOption("acceptable", option);
      capa["optional"]["acceptable"]["name"] = "Acceptable pushed streamids";
      capa["optional"]["acceptable"]["help"] =
        "What to do with the streamids for incoming pushes, if this is a listener SRT connection";
      capa["optional"]["acceptable"]["option"] = "--acceptable";
      capa["optional"]["acceptable"]["short"] = "T";
      capa["optional"]["acceptable"]["default"] = 0;
      capa["optional"]["acceptable"]["type"] = "select";
      capa["optional"]["acceptable"]["select"][0u][0u] = 0;
      capa["optional"]["acceptable"]["select"][0u][1u] = "Set streamid as wildcard";
      capa["optional"]["acceptable"]["select"][1u][0u] = 1;
      capa["optional"]["acceptable"]["select"][1u][1u] = "Ignore all streamids";
      capa["optional"]["acceptable"]["select"][2u][0u] = 2;
      capa["optional"]["acceptable"]["select"][2u][1u] = "Disallow non-matching streamid";
      capa["optional"]["raw"]["name"] = "Raw input mode";
      capa["optional"]["raw"]["help"] = "Enable raw MPEG-TS passthrough mode";
      capa["optional"]["raw"]["option"] = "--raw";

      option.null();
      option["long"] = "raw";
      option["short"] = "R";
      option["help"] = "Enable raw MPEG-TS passthrough mode";
      config->addOption("raw", option);

      option.null();
      option["arg"] = "integer";
      option["long"] = "idletimeout";
      option["short"] = "I";
      option["help"] = "Close the SRT connection and exit when no packet was delivered to a track, or the stream had no live track, for this many ms (0 = never)";
      option["value"].append(10000);
      config->addOption("idletimeout", option);
      capa["optional"]["idletimeout"]["name"] = "Idle timeout (ms)";
      capa["optional"]["idletimeout"]["help"] =
        "If no demuxed packet reaches a track for this many milliseconds, or the stream has had no "
        "live track for this many milliseconds while data keeps arriving, the connection is closed "
        "and the input exits so it can be restarted cleanly. Protects against a remote that keeps "
        "the SRT session alive but never sends usable media, and against a pull that stays alive "
        "while its stream has no tracks. The first track gets the same grace period from connect. "
        "0 disables both checks.";
      capa["optional"]["idletimeout"]["option"] = "--idletimeout";
      capa["optional"]["idletimeout"]["type"] = "uint";
      capa["optional"]["idletimeout"]["default"] = 10000;

      capa["optional"]["datatrack"]["name"] = "MPEG Data track parser";
      capa["optional"]["datatrack"]["help"] = "Which parser to use for data tracks";
      capa["optional"]["datatrack"]["type"] = "select";
      capa["optional"]["datatrack"]["option"] = "--datatrack";
      capa["optional"]["datatrack"]["short"] = "D";
      capa["optional"]["datatrack"]["default"] = "";
      capa["optional"]["datatrack"]["select"][0u][0u] = "";
      capa["optional"]["datatrack"]["select"][0u][1u] = "None / disabled";
      capa["optional"]["datatrack"]["select"][1u][0u] = "json";
      capa["optional"]["datatrack"]["select"][1u][1u] = "2b size-prepended JSON";

      option.null();
      option["long"] = "datatrack";
      option["short"] = "D";
      option["arg"] = "string";
      option["default"] = "";
      option["help"] = "Which parser to use for data tracks";
      config->addOption("datatrack", option);
    } else {
      // Setup for a thread for push-based input
      srtConn = new Socket::SRTConnection(s);
      streamName = baseStreamName;
      std::string streamid = srtConn->getStreamName();
      if (streamid.size()) { INFO_MSG("Received SRT streamid '%s'", streamid.c_str()); }
      if (accMode == 0){
        if (streamid.size()) { streamName += "+" + streamid; }
      }else if(accMode == 2){
        if (streamName != streamid){
          FAIL_MSG("Stream ID '%s' does not match stream name, push blocked", streamid.c_str());
          srtConn->close();
          delete srtConn;
          srtConn = 0;
        }
      }
      Util::sanitizeName(streamName);
      Util::setStreamName(streamName);
      // Handle CONN_OPEN trigger, if needed
      // Not for a connection that was already refused above: it has no srtConn to read the address from
      if (srtConn && Triggers::shouldTrigger("CONN_OPEN", streamName)) {
        std::string payload = streamName + "\n" + srtConn->remoteaddr.host() + "\n" + capa["name"].asStringRef() + "\n" + streamid;
        if (!Triggers::doTrigger("CONN_OPEN", payload, streamName)) {
          WARN_MSG("Incoming connection denied by CONN_OPEN trigger");
          srtConn->close();
          delete srtConn;
          srtConn = 0;
        }
      }
      armIdleWatchdog();
    }
    lastTimeStamp = 0;
    timeStampOffset = 0;
    singularFlag = true;
  }

  /// Reads the idle timeout setting and configures the SRT socket so blocking reads return
  /// periodically, which is what allows getNext() to notice a silent-but-connected remote.
  void InputTSSRT::armIdleWatchdog(){
    idleTimeout = config->getInteger("idletimeout");
    lastRecvMs = Util::bootMS();
    lastTrackMs = lastRecvMs; // The first track gets the same grace period as any later gap.
    if (!idleTimeout || !srtConn || !*srtConn){return;}
    // Wake up at least every second, or faster for short timeouts, so the check is timely.
    uint64_t pollMs = idleTimeout < 1000 ? idleTimeout : 1000;
    srtConn->setRecvTimeout(pollMs);
  }

  /// Every accepted connection gets its own InputTSSRT in a thread of the listener, which outlives
  /// them all. The connection is closed here as well, for a thread that returned before it reached
  /// streamMainLoop() (for example when the buffer could not be started).
  InputTSSRT::~InputTSSRT(){
    if (srtConn){
      srtConn->close();
      delete srtConn;
      srtConn = 0;
    }
  }

  /// Cleans up any left-over data for the current stream
  void InputTSSRT::onCrash() {
    WARN_MSG("SRT input crashed. Cleaning.");
    streamName = config->getString("streamname");
    // Wipe pull semaphore
    {
      IPC::semaphore pullLock;
      pullLock.open(std::string("/MstPull_" + streamName).c_str(), O_CREAT | O_RDWR, ACCESSPERMS, 1);
      pullLock.unlink();
    }
  }

  bool InputTSSRT::checkArguments(){
    if (config->getString("datatrack") == "json"){
      tsStream.setRawDataParser(TS::JSON);
    }
    return true;
  }

  /// Live Setup of SRT Input. Runs only if we are the "main" thread
  bool InputTSSRT::preRun(){
    Socket::SRT::libraryInit();
    accMode = config->getInteger("acceptable");
    rawMode = config->getBool("raw");
    if (rawMode){INFO_MSG("Entering raw mode");}
    if (srtConn && *srtConn){return true;}
    std::string source = config->getString("input");
    standAlone = false;
    HTTP::URL u(source);
    INFO_MSG("Parsed url: %s", u.getUrl().c_str());
    if (Socket::interpretSRTMode(u) == "listener"){
      std::map<std::string, std::string> arguments;
      arguments["maxbw"] = "0"; // Ensure maxbw defaults to 0 (relative) rather than -1 (infinite)
      HTTP::parseVars(u.args, arguments);
      sSock = Socket::SRTServer(u.getPort(), u.host, arguments, false);
      struct sigaction new_action;
      struct sigaction cur_action;
      new_action.sa_sigaction = signal_handler;
      sigemptyset(&new_action.sa_mask);
      new_action.sa_flags = SA_SIGINFO;
      sigaction(SIGINT, &new_action, &cur_action);
      if (cur_action.sa_sigaction && cur_action.sa_sigaction != oldSignal){
        if (oldSignal){WARN_MSG("Multiple signal handlers! I can't deal with this.");}
        oldSignal = cur_action.sa_sigaction;
      }
      sigaction(SIGHUP, &new_action, &cur_action);
      if (cur_action.sa_sigaction && cur_action.sa_sigaction != oldSignal){
        if (oldSignal){WARN_MSG("Multiple signal handlers! I can't deal with this.");}
        oldSignal = cur_action.sa_sigaction;
      }
      sigaction(SIGTERM, &new_action, &cur_action);
      if (cur_action.sa_sigaction && cur_action.sa_sigaction != oldSignal){
        if (oldSignal){WARN_MSG("Multiple signal handlers! I can't deal with this.");}
        oldSignal = cur_action.sa_sigaction;
      }
    }else{
      std::map<std::string, std::string> arguments;
      HTTP::parseVars(u.args, arguments);

      std::string addData;
      if (arguments.count("streamid")){addData = arguments["streamid"];}
      size_t connectCnt = 0;
      do{
        if (!srtConn){srtConn = new Socket::SRTConnection();}
        srtConn->connect(u.host, u.getPort(), "input", arguments);
        if (!*srtConn){Util::sleep(1000);}
        ++connectCnt;
      }while (!*srtConn && connectCnt < 10);
      if (!*srtConn){
        // Returning true here would make Input::stream() spawn a MistInBuffer for a source we never
        // reached. That buffer then sits in WAIT with no tracks for its full input timeout (30 s by
        // default) while every output blocks on it, which is the zombie-buffer cycle of NMW-3124.
        // Fail preRun instead: Input::boot() exits via exitAndLogReason() with code 1, which the
        // angel treats as a clean exit (input.cpp, "exitCode == 0 || exitCode == 1"), so the angel
        // releases /MstSemPull_<stream> and the controller re-pulls from OFF on its next tick.
        WARN_MSG("Connecting to %s timed out", u.getUrl().c_str());
        Util::logExitReason(ER_READ_START_FAILURE, "Could not connect to SRT source %s", u.getUrl().c_str());
        return false;
      }
      armIdleWatchdog();
    }
    return true;
  }

  /// Checks the idle watchdog. Returns true (after logging the exit reason and closing the SRT
  /// connection) when no usable packet was produced for more than idleTimeout ms.
  bool InputTSSRT::idleWatchdogExpired(){
    if (!idleTimeout || !srtConn || !*srtConn){return false;}
    uint64_t now = Util::bootMS();
    if (now <= lastRecvMs + idleTimeout){return false;}
    WARN_MSG("No usable data received over SRT for %" PRIu64 " ms (limit %" PRIu64 " ms) - closing connection", now - lastRecvMs, idleTimeout);
    Util::logExitReason(ER_CLEAN_INACTIVE, "SRT connection idle for %" PRIu64 " ms", now - lastRecvMs);
    srtConn->close();
    return true;
  }

  /// No-tracks watchdog (NMW-3129, defence in depth). Returns true (after logging the exit reason
  /// and closing the SRT connection) when the stream has had no live track for more than
  /// idleTimeout ms even though data may still be arriving. Shares idleTimeout with the idle
  /// watchdog, so --idletimeout 0 disables this check as well.
  bool InputTSSRT::noTracksWatchdogExpired(){
    if (!idleTimeout || !srtConn || !*srtConn){return false;}
    uint64_t now = Util::bootMS();
    if (now <= lastTrackMs + idleTimeout){return false;}
    WARN_MSG("Stream has had no live track for %" PRIu64 " ms (limit %" PRIu64 " ms) - closing SRT connection", now - lastTrackMs, idleTimeout);
    Util::logExitReason(ER_CLEAN_INACTIVE, "SRT stream had no live track for %" PRIu64 " ms", now - lastTrackMs);
    srtConn->close();
    return true;
  }

  /// Refreshes the no-tracks watchdog once the stream metadata holds at least one valid track.
  /// Called after a packet has been handed to a track index, so a packet that maps to a track that
  /// is no longer valid in the shared metadata does not count.
  void InputTSSRT::refreshTrackWatchdog(){
    if (!idleTimeout || !M){return;}
    uint64_t now = Util::bootMS();
    // Walking the shared track list per packet is wasteful; 250 ms of lag is irrelevant next to
    // an idleTimeout measured in seconds.
    if (now < lastTrackMs + 250){return;}
    if (M.getValidTracks().size()){lastTrackMs = now;}
  }

  // Retrieve the next packet to be played from the srt connection.
  void InputTSSRT::getNext(size_t idx){
    // Outer loop: repeats when a demuxed packet belongs to a track we cannot map (e.g. a PID with an
    // unknown codec, or H264 without SPS/PPS so initializeMetadata never added it). This used to be
    // a self-recursive getNext() call, which neither bounded the stack nor let the watchdog see
    // that no usable packet was coming out of the session.
    while (config->is_active){
      thisPacket.null();
      if (idleWatchdogExpired() || noTracksWatchdogExpired()){return;}
      bool hasPacket = tsStream.hasPacket();
      while (!hasPacket && srtConn && *srtConn && config->is_active){

        size_t recvSize = srtConn->RecvNow();
        if (recvSize){
          if (rawMode){
            // Raw mode forwards bytes without demuxing, so received bytes are usable data.
            lastRecvMs = Util::bootMS();
            keepAlive();
            rawBuffer.append(srtConn->recvbuf, recvSize);
            if (rawBuffer.size() >= 1316 && (lastRawPacket == 0 || lastRawPacket != Util::bootMS())){
              if (rawIdx == INVALID_TRACK_ID){
                rawIdx = meta.addTrack();
                meta.setType(rawIdx, "meta");
                meta.setCodec(rawIdx, "rawts");
                meta.setID(rawIdx, 1);
                userSelect[rawIdx].reload(streamName, rawIdx, COMM_STATUS_ACTSOURCEDNT);
              }
              uint64_t packetTime = Util::bootMS();
              thisPacket.genericFill(packetTime, 0, 1, rawBuffer, rawBuffer.size(), 0, 0);
              lastRawPacket = packetTime;
              rawBuffer.truncate(0);
              refreshTrackWatchdog();
              return;
            }
            continue;
          }
          if (assembler.assemble(tsStream, srtConn->recvbuf, recvSize, true)){hasPacket = tsStream.hasPacket();}
        }else if (srtConn && *srtConn){
          // A zero-byte read on a still-connected socket means the receive timed out (or an
          // asynchronous read found nothing).
          Util::sleep(10);
        }
        // The watchdog is checked on every pass, not only on zero-byte reads: a remote that keeps
        // sending bytes the demuxer never turns into a usable packet must not keep us alive either.
        // lastRecvMs is only refreshed below, once a packet has been mapped to a track.
        if (!hasPacket && (idleWatchdogExpired() || noTracksWatchdogExpired())){return;}
      }
      if (hasPacket){tsStream.getEarliestPacket(thisPacket);}

      if (!thisPacket){
        if (srtConn && *srtConn){
          INFO_MSG("Could not getNext TS packet!");
          Util::logExitReason(ER_FORMAT_SPECIFIC, "internal TS parser error");
        }else{
          Util::logExitReason(ER_CLEAN_REMOTE_CLOSE, "SRT connection close");
        }
        return;
      }

      tsStream.initializeMetadata(meta);
      thisIdx = M.trackIDToIndex(thisPacket.getTrackId(), getpid());
      if (thisIdx != INVALID_TRACK_ID){break;}
      // Unmappable track: drop the packet and fetch the next one without refreshing the watchdog.
    }
    if (!thisPacket || thisIdx == INVALID_TRACK_ID){
      thisPacket.null();
      return;
    }
    // A packet that maps to a known track is the only thing that counts as "not idle".
    lastRecvMs = Util::bootMS();
    // The no-tracks watchdog additionally requires that track to still be valid in the metadata.
    refreshTrackWatchdog();

    uint64_t pktTimeWithOffset = thisPacket.getTime() + timeStampOffset;
    if (lastTimeStamp || timeStampOffset){
      uint64_t targetTime = Util::bootMS() - M.getBootMsOffset();
      if (targetTime + 5000 < pktTimeWithOffset || targetTime > pktTimeWithOffset + 5000){
        INFO_MSG("Timestamp jump " PRETTY_PRINT_MSTIME " -> " PRETTY_PRINT_MSTIME ", compensating.",
                 PRETTY_ARG_MSTIME(targetTime), PRETTY_ARG_MSTIME(pktTimeWithOffset));
        timeStampOffset += (targetTime - pktTimeWithOffset);
        pktTimeWithOffset = thisPacket.getTime() + timeStampOffset;
      }
    }
    if (!bootMSOffsetCalculated){
      meta.setBootMsOffset((int64_t)Util::bootMS() - (int64_t)pktTimeWithOffset);
      bootMSOffsetCalculated = true;
    }
    lastTimeStamp = pktTimeWithOffset;
    thisPacket.setTime(pktTimeWithOffset);
    thisTime = pktTimeWithOffset;
  }

  /// Called by Input::stream() once the buffer is up and the shared metadata is mapped, right before
  /// the first getNext(). Both watchdog clocks are re-armed here: they were seeded at connect time in
  /// armIdleWatchdog(), but Util::startInput() can block for up to 60 s waiting for a previous buffer
  /// to leave SHUTDOWN or for the new one to come online. Measuring the grace period from connect
  /// would make the very first getNext() exit a perfectly healthy session on a slow box.
  bool InputTSSRT::openStreamSource(){
    lastRecvMs = Util::bootMS();
    lastTrackMs = lastRecvMs;
    return true;
  }

  void InputTSSRT::streamMainLoop(){
    // If we are not a connection thread and have no srtConn, we are the main thread of a listener and
    // should start accepting pushes. A connection thread whose connection is already gone (or was
    // denied) must not end up in here: it would become a second accept loop that never exits.
    if (!isThread() && (!srtConn || !*srtConn)){
      cfgPointer = config;
      baseStreamName = streamName;
      while (config->is_active && sSock.connected()){
        Socket::SRTConnection * S = new Socket::SRTConnection();
        *S = sSock.accept();
        if (S->connected()){// check if the new connection is valid
          // spawn a new thread for this connection
          std::thread T([S](){
            Mist::InputTSSRT inp(cfgPointer, *S);
            inp.setSingular(false);
            inp.run();
            delete S;
          });
          // detach it, no need to keep track of it anymore
          T.detach();
          HIGH_MSG("Spawned new thread for socket %i", S->getSocket());
        }
      }
      Socket::SRT::libraryCleanup();
      return;
    }
    // If we are here: we have a proper connection (either accepted or pull input) and should start parsing it as such
    if (srtConn && *srtConn){Input::streamMainLoop();}
    if (srtConn){srtConn->close();}
    if (isThread()){
      // The SRT library is shared by the whole process: cleaning it up here would close the listening
      // socket and every other accepted connection, and the alarm(2) set by libraryCleanup() would
      // then kill the process. Only the main thread may do that.
      // If this thread was told to shut down the input (is_active is shared by all threads), the main
      // thread is still blocked in accept(). Closing the listening socket wakes it up.
      if (!config->is_active){sSock.close();}
      return;
    }
    Socket::SRT::libraryCleanup();
  }

  bool InputTSSRT::needsLock(){return false;}

  void InputTSSRT::setSingular(bool newSingular){singularFlag = newSingular;}

  void InputTSSRT::connStats(Comms::Connections &statComm){
    srtConn->connTime();
    statComm.setUp(srtConn->dataUp());
    statComm.setDown(srtConn->dataDown());
    statComm.setPacketCount(srtConn->packetCount());
    statComm.setPacketLostCount(srtConn->packetLostCount());
    statComm.setPacketRetransmitCount(srtConn->packetRetransmitCount());
    statComm.setPacketRecoverCount(srtConn->packetRecoverCount());
    statComm.setRoundTripTime(srtConn->RTT());
    statComm.setLatency(srtConn->Latency());
  }

}// namespace Mist
