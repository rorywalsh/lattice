#include "LatticeClapPlugin.h"
#include "../LatticeProcessor.h"
#include <cmath>
#include <nlohmann/json.hpp>
#include PLUGIN_INFO_HEADER // Include the dynamically generated header

#if LATTICE_WINDOWS
#include <iomanip>
#include <windows.h>
#elif LATTICE_MACOS
extern "C" {
bool attachViewToParent(void *childView,
                        void *parentView); // Forward declaration
bool resizeView(void *view, uint32_t width,
                uint32_t height); // Forward declaration
}
#elif LATTICE_LINUX
#include "../LinuxWebviewProcess/webview_binary.h"
#include <X11/Xlib.h>
#endif

#if LATTICE_HAS_ARA_CLAP
namespace {
const ARA::ARAFactory *lattice_ara_get_factory(const clap_plugin_t *plugin) {
  auto *self = static_cast<const LatticeClapPlugin *>(plugin->plugin_data);
  if (!self) {
    return nullptr;
  }
  return self->getAraFactory();
}

const ARA::ARAPlugInExtensionInstance *lattice_ara_bind_to_document_controller(
    const clap_plugin_t *plugin,
    ARA::ARADocumentControllerRef documentControllerRef,
    ARA::ARAPlugInInstanceRoleFlags knownRoles,
    ARA::ARAPlugInInstanceRoleFlags assignedRoles) {
  auto *self = static_cast<const LatticeClapPlugin *>(plugin->plugin_data);
  if (!self) {
    return nullptr;
  }

  return self->bindToAraDocumentController(documentControllerRef, knownRoles,
                                           assignedRoles);
}

const clap_ara_plugin_extension_t lattice_ara_plugin_extension = {
    .get_factory = lattice_ara_get_factory,
    .bind_to_document_controller = lattice_ara_bind_to_document_controller,
};
} // namespace
#endif

LatticeClapPlugin::LatticeClapPlugin(const clap_host *host,
                                     lattice::Processor &processor)
    : clap::helpers::Plugin<clap::helpers::MisbehaviourHandler::Ignore,
                            clap::helpers::CheckingLevel::Maximal>(
          getDescriptor(), host),
      processor(processor)
#if LATTICE_LINUX
      ,
      instanceMap(
          lattice::SharedMemoryQueue::CreateDefaultInstanceTracker(true)),
      memoryQueue("/lattice_" + instanceMap.getInstanceId(), 100, 65536)
#endif
{

  lattice::logDebug << "Logger initialized and ready!";

  if (processor.getMountPoint().empty()) {
    const auto binaryPath = lattice::File::getBinaryFileAndPath();
    const auto binaryDir = lattice::File::getParentDirectory(binaryPath);
    const auto binaryName = lattice::File::getBinaryFileName();
    const auto binaryStem = std::filesystem::path(binaryName).stem().string();

    const auto candidateA = lattice::File::joinPath(binaryDir, "Resources");
    const auto candidateB =
        lattice::File::joinPath(binaryDir, binaryName, "Contents", "Resources");
    const auto candidateC =
        lattice::File::joinPath(binaryDir, binaryStem, "Contents", "Resources");
    const auto candidateD = lattice::File::joinPath(
        binaryDir, binaryName + "_resources", "Contents", "Resources");

    auto hasIndex = [](const std::string &dir) {
      return lattice::File::directoryExists(dir) &&
             lattice::File::exists(lattice::File::joinPath(dir, "index.html"));
    };

    if (hasIndex(candidateA)) {
      processor.setMountPoint(candidateA);
    } else if (hasIndex(candidateB)) {
      processor.setMountPoint(candidateB);
    } else if (hasIndex(candidateC)) {
      processor.setMountPoint(candidateC);
    } else if (hasIndex(candidateD)) {
      processor.setMountPoint(candidateD);
    }

    if (!processor.getMountPoint().empty()) {
      lattice::logDebug << "Auto-set mount point to: "
                        << processor.getMountPoint();
    }
  }

  auto functionName = processor.getWebViewSendFunctionName();
  processor.sendWebViewMessage = [this,
                                  functionName](const nlohmann::json &message) {
    InFlightGuard guard(inFlight);
    // Don't enqueue if we're shutting down to prevent race condition
    if (isShuttingDown.load(std::memory_order_acquire)) {
      return;
    }
    std::stringstream fullScript;
    fullScript << "(function(m){"
               << "var fn='" << functionName << "';"
               << "if(typeof window[fn]==='function'){window[fn](m);}"
               << "else{window.__latticePendingMessages=window.__"
                  "latticePendingMessages||[];window.__latticePendingMessages."
                  "push({fn:fn,msg:m});}"
               << "})(" << message.dump() << ")";
    webviewMessageQueue.enqueue(fullScript.str());

    // Proactively request a main-thread callback so queued messages are
    // processed even when audio process/timer callbacks are intermittent.
    if (auto *host = _host.host()) {
      host->request_callback(host);
    }
  };

  processor.setWebViewHtml = [this](const std::string &html) {
    InFlightGuard guard(inFlight);
    // Don't access webview if we're shutting down to prevent race condition
    if (isShuttingDown.load(std::memory_order_acquire)) {
      return;
    }
#ifdef LATTICE_LINUX

#else
    if (webview) {
      webview->setHTML(html);
    } else {
      lattice::logDebug << "setWebViewHtml called but webview is null!";
    }
#endif
  };

  processor.addParameterChange = [this](lattice::ParameterChange param) {
    InFlightGuard guard(inFlight);
    // Don't enqueue if we're shutting down to prevent race condition
    if (!isShuttingDown.load(std::memory_order_acquire)) {
      parameterChanges.enqueue(param);
    }
  };

  processor.addOutputNoteEvent = [this](lattice::OutputNoteEvent noteEvent) {
    InFlightGuard guard(inFlight);
    // Don't enqueue if we're shutting down to prevent race condition
    if (!isShuttingDown.load(std::memory_order_acquire)) {
      outputNoteEvents.enqueue(noteEvent);
    }
  };

  processor.addRawMidiEvent = [this](lattice::RawMidiEvent midiEvent) {
    InFlightGuard guard(inFlight);
    // Don't enqueue if we're shutting down to prevent race condition
    if (!isShuttingDown.load(std::memory_order_acquire)) {
      rawMidiEvents.enqueue(midiEvent);
    }
  };

  processor.requestGuiResize = [this](uint32_t width, uint32_t height) -> bool {
    // The requested size comes from the web UI in logical (CSS) pixels, but
    // the host expects physical pixels.
    const uint32_t physicalW = toPhysical(width);
    const uint32_t physicalH = toPhysical(height);

    if (auto *host = _host.host()) {
      if (auto *gui =
              (const clap_host_gui *)host->get_extension(host, CLAP_EXT_GUI)) {
        return gui->request_resize(host, physicalW, physicalH);
      }
    }
    return false;
  };

  processor.applyGuiResize = [this](uint32_t width, uint32_t height) {
    // Directly call guiSetSize to resize the webview
    // This is needed for hosts that accept resize but don't call guiSetSize
    // back
    // The size comes from the web UI in logical (CSS) pixels.
    currentWidth = width;
    currentHeight = height;
    applyScaledSize();
  };

#ifdef LATTICE_LINUX
  webviewProcessPath = createTempFile(
      std::string("/tmp/latWV_" + instanceMap.getInstanceId() + "XXXXXX")
          .c_str());
#endif
}

LatticeClapPlugin::LatticeClapPlugin(
    const clap_host *host, std::unique_ptr<lattice::Processor> processorOwner)
    : LatticeClapPlugin(host, *processorOwner) {
  ownedProcessor = std::move(processorOwner);
}

LatticeClapPlugin::~LatticeClapPlugin() {
  // Set the shutdown flag so no new callbacks touch the queues or webview, then wait only for
  // those that are already in flight (instead of sleeping for a fixed 200 ms on every instance).
  isShuttingDown.store(true, std::memory_order_release);
  while (inFlight.load(std::memory_order_acquire) != 0) {
    std::this_thread::yield();
  }

  // Drain any remaining items from queues to prevent assertion on destruction
  lattice::ParameterChange paramDummy;
  while (parameterChanges.try_dequeue(paramDummy)) {
    // Just drain, don't process
  }
  lattice::OutputNoteEvent noteDummy;
  while (outputNoteEvents.try_dequeue(noteDummy)) {
    // Just drain, don't process
  }
  lattice::RawMidiEvent midiDummy;
  while (rawMidiEvents.try_dequeue(midiDummy)) {
    // Just drain, don't process
  }

#ifdef LATTICE_LINUX
  // Terminate the webview process
  unlink(std::string(webviewProcessPath).c_str());
#endif

  // Detach callbacks before an owned processor is destroyed so its idle
  // thread/engine teardown cannot call back into this plugin.
  if (ownedProcessor) {
    processor.sendWebViewMessage = [](nlohmann::json) {};
    processor.setWebViewHtml = [](std::string) {};
    processor.addParameterChange = [](lattice::ParameterChange) {};
    processor.addOutputNoteEvent = [](lattice::OutputNoteEvent) {};
    processor.addRawMidiEvent = [](lattice::RawMidiEvent) {};
    processor.requestGuiResize = [](uint32_t, uint32_t) { return false; };
    processor.applyGuiResize = [](uint32_t, uint32_t) {};
    processor.araCallback = [](const ARA::PlugIn::DocumentController*,
                               const nlohmann::json&) {};
    processor.enqueueAraAnalysisJob = [](const lattice::AraAnalysisJob&) {};
    processor.publishAraAnalysisResult = [](const lattice::AraAnalysisResult&) {};
    processor.getAraFactory = []() { return static_cast<const void*>(nullptr); };
    processor.bindToAraDocumentController =
        [](void*, uint32_t, uint32_t) { return static_cast<const void*>(nullptr); };
  }
}

uint32_t LatticeClapPlugin::audioPortsCount(bool isInput) const noexcept {
  if (isInput)
    return static_cast<uint32_t>(
        processor.getChannelConfig().getNumInputBuses());
  else
    return static_cast<uint32_t>(
        processor.getChannelConfig().getNumOutputBuses());
}

bool LatticeClapPlugin::audioPortsInfo(
    uint32_t index, bool isInput, clap_audio_port_info *info) const noexcept {
  if (isInput) {
    if (static_cast<size_t>(index) >=
        processor.getChannelConfig().getNumInputBuses())
      return false;

    info->channel_count =
        processor.getChannelConfig().getNumInputChannels(index);
    snprintf(info->name, sizeof(info->name) - 1, "%s",
             processor.getChannelConfig().getInputBusName(index).c_str());
  } else {
    if (static_cast<size_t>(index) >=
        processor.getChannelConfig().getNumOutputBuses())
      return false;

    info->channel_count =
        processor.getChannelConfig().getNumOutputChannels(index);
    snprintf(info->name, sizeof(info->name) - 1, "%s",
             processor.getChannelConfig().getOutputBusName(index).c_str());
  }

  info->id = index;

  // use unique buffers for input/output
  info->in_place_pair = CLAP_INVALID_ID;

  // Cabbage currently processes float32 only. Do not advertise 64-bit support:
  // hosts are then allowed to use data32, as Lattice's process path expects.
  if (index == 0)
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
  else
    info->flags = 0;

  // Map channel count to the appropriate CLAP port type string
  if (info->channel_count == 1)       info->port_type = CLAP_PORT_MONO;
  else if (info->channel_count == 2)  info->port_type = CLAP_PORT_STEREO;
  else                                info->port_type = nullptr;

  return true;
}

// ---------------------------------------------------------------------------
// Audio ports config extension
// ---------------------------------------------------------------------------

static const char* clapPortType(int channels) noexcept
{
    if (channels == 1) return CLAP_PORT_MONO;
    if (channels == 2) return CLAP_PORT_STEREO;
    return nullptr;
}

uint32_t LatticeClapPlugin::audioPortsConfigCount() const noexcept
{
    return static_cast<uint32_t>(processor.getChannelConfig().configs.size());
}

bool LatticeClapPlugin::audioPortsGetConfig(uint32_t index,
                                             clap_audio_ports_config *config) const noexcept
{
    const auto channelConfig = processor.getChannelConfig();
    const auto& configs = channelConfig.configs;
    if (index >= configs.size()) return false;
    const auto& cfg = configs[index];

    config->id = cfg.id;
    snprintf(config->name, sizeof(config->name) - 1, "%s", cfg.name.c_str());
    config->input_port_count  = static_cast<uint32_t>(cfg.inputBuses.size());
    config->output_port_count = static_cast<uint32_t>(cfg.outputBuses.size());

    config->has_main_input = !cfg.inputBuses.empty();
    if (config->has_main_input)
    {
        config->main_input_channel_count = static_cast<uint32_t>(cfg.inputBuses[0].numChannels);
        config->main_input_port_type     = clapPortType(cfg.inputBuses[0].numChannels);
    }

    config->has_main_output = !cfg.outputBuses.empty();
    if (config->has_main_output)
    {
        config->main_output_channel_count = static_cast<uint32_t>(cfg.outputBuses[0].numChannels);
        config->main_output_port_type     = clapPortType(cfg.outputBuses[0].numChannels);
    }

    return true;
}

bool LatticeClapPlugin::audioPortsSetConfig(clap_id configId) noexcept
{
    processor.selectAudioPortsConfig(static_cast<uint32_t>(configId));
    return true;
}

bool LatticeClapPlugin::matchAudioPortsConfig(
    const clap_audio_port_configuration_request_t *requests,
    uint32_t requestCount, uint32_t *configIndex) const noexcept
{
    if (!requests || requestCount == 0 || !configIndex)
        return false;

    const auto channelConfig = processor.getChannelConfig();
    const auto &configs = channelConfig.configs;
    for (uint32_t index = 0; index < configs.size(); ++index)
    {
        const auto &config = configs[index];
        size_t inputCount = 0;
        size_t outputCount = 0;
        for (uint32_t i = 0; i < requestCount; ++i)
            (requests[i].is_input ? inputCount : outputCount)++;

        if (config.inputBuses.size() != inputCount ||
            config.outputBuses.size() != outputCount)
            continue;

        bool matches = true;
        for (uint32_t i = 0; i < requestCount && matches; ++i)
        {
            const auto &request = requests[i];
            const auto &buses = request.is_input ? config.inputBuses
                                                 : config.outputBuses;
            if (request.port_index >= buses.size() ||
                buses[request.port_index].numChannels !=
                    static_cast<int>(request.channel_count))
                matches = false;
        }

        if (matches)
        {
            *configIndex = index;
            return true;
        }
    }
    return false;
}

bool LatticeClapPlugin::configurableAudioPortsCanApplyConfiguration(
    const clap_audio_port_configuration_request_t *requests,
    uint32_t requestCount) const noexcept
{
    uint32_t configIndex = 0;
    return matchAudioPortsConfig(requests, requestCount, &configIndex);
}

bool LatticeClapPlugin::configurableAudioPortsApplyConfiguration(
    const clap_audio_port_configuration_request_t *requests,
    uint32_t requestCount) noexcept
{
    uint32_t configIndex = 0;
    if (!matchAudioPortsConfig(requests, requestCount, &configIndex))
        return false;

    const auto channelConfig = processor.getChannelConfig();
    const auto &config = channelConfig.configs[configIndex];
    processor.selectAudioPortsConfig(config.id);
    return true;
}

bool LatticeClapPlugin::stateSave(const clap_ostream *ostream) noexcept {
  auto json = processor.savePluginState();
  auto res = ostream->write(ostream, json.dump().data(), json.dump().size());
  return (res == -1 ? false : true);
}

bool LatticeClapPlugin::stateLoad(const clap_istream *istream) noexcept {

  std::vector<char> buffer;
  const int64_t chunkSize = 2048; // Read in chunks

  while (true) {
    // Reserve space for the next chunk
    size_t old_size = buffer.size();
    buffer.resize(old_size + chunkSize);

    // Read the next chunk. A short read does not mean EOF: hosts may hand us
    // the state a few bytes at a time, so keep reading until read() returns 0.
    int64_t bytes_read =
        istream->read(istream, buffer.data() + old_size, chunkSize);

    if (bytes_read < 0)
      return false; // Error reading from the stream

    buffer.resize(old_size + bytes_read);

    if (bytes_read == 0)
      break;
  }

  // Parse the JSON data
  try {
    std::string json_str(buffer.begin(), buffer.end());
    nlohmann::json json = nlohmann::json::parse(json_str); // Parse JSON string
    processor.loadPluginState(
        json); // Load the plugin state from the JSON object
    return true;
  } catch (const std::exception &e) {
    // Handle JSON parsing errors
    std::cerr << "Failed to parse JSON: " << e.what() << std::endl;
    return false;
  }
}

bool LatticeClapPlugin::paramsInfo(uint32_t paramId,
                                   clap_param_info *info) const noexcept {
  auto numParameters = processor.getParameters().size();

  if (paramId >= numParameters)
    return false;

  const auto p = processor.getParameters()[paramId];

  info->id = paramId;
  info->flags = CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_MODULATABLE;

  // Check if this parameter should be stepped (discrete values)
  // A parameter is stepped if increment >= 1.0, indicating integer steps
  if (p.increment >= 1.0f) {
    info->flags |= CLAP_PARAM_IS_STEPPED;
  }

  strncpy(info->name, p.name.c_str(), CLAP_NAME_SIZE);
  strncpy(info->module, "", CLAP_NAME_SIZE);

  // Report actual parameter range to host (not normalized 0-1)
  info->min_value = p.min;
  info->max_value = p.max;

  // Calculate default value from the parameter's range
  // If no default is set, use the parameter's current value or min
  info->default_value = p.fromNormalised(0.5f); // Default to midpoint

  return true;
}

bool LatticeClapPlugin::notePortsInfo(
    uint32_t index, bool isInput, clap_note_port_info *info) const noexcept {
  if (index != 0)
    return false;

  info->id = isInput ? 0 : 1; // Different IDs for input and output ports
  info->supported_dialects = CLAP_NOTE_DIALECT_MIDI |
                             CLAP_NOTE_DIALECT_MIDI_MPE |
                             CLAP_NOTE_DIALECT_CLAP;
  info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
  snprintf(info->name, sizeof(info->name), "%s",
           isInput ? "Note Input" : "Note Output");

  return true;
}

bool LatticeClapPlugin::paramsValue(clap_id paramId, double *value) noexcept {
  auto numParameters = processor.getParameters().size();

  if (paramId > numParameters)
    return false;

  // Return the parameter's actual value in its defined range [min, max]
  // Note: Parameter.value should be stored denormalized (in actual range)
  *value = processor.getParameter(paramId).fromNormalised(
      processor.getParameters()[paramId].value);
  return true;
}

bool LatticeClapPlugin::paramsValueToText(clap_id paramId, double value,
                                          char *display,
                                          uint32_t size) noexcept {
  auto numParameters = processor.getParameters().size();

  if (paramId > numParameters)
    return false;

  const auto& param = processor.getParameter(paramId);
  // Include prefix/suffix text around the numeric value
  snprintf(display, size, "%s%.2f%s",
           param.prefix.c_str(), value, param.suffix.c_str());

  return true;
}

bool LatticeClapPlugin::paramsTextToValue(clap_id paramId, const char *display,
                                          double *value) noexcept {
  auto numParameters = processor.getParameters().size();

  if (paramId > numParameters)
    return false;

  // Strip prefix/suffix text before parsing the numeric value
  const auto& param = processor.getParameter(paramId);
  std::string text(display);
  if (!param.prefix.empty() && text.find(param.prefix) == 0)
    text = text.substr(param.prefix.size());
  if (!param.suffix.empty() && text.size() >= param.suffix.size() &&
      text.rfind(param.suffix) == text.size() - param.suffix.size())
    text = text.substr(0, text.size() - param.suffix.size());

  *value = strtod(text.c_str(), nullptr);

  return true;
}

uint32_t LatticeClapPlugin::paramsCount() const noexcept {
  return static_cast<uint32_t>(processor.getParameters().size());
}

void LatticeClapPlugin::reserveChannelBuffers(uint32_t maxFrameCount) {
  const auto io = processor.getChannelConfig();
  inputChannelPointers.reserve(
      static_cast<size_t>(io.getTotalNumInputChannels()));
  outputChannelPointers.reserve(
      static_cast<size_t>(io.getTotalNumOutputChannels()));
  silentInputScratch.assign(maxFrameCount, 0.0f);
  silentOutputScratch.assign(maxFrameCount, 0.0f);
}

bool LatticeClapPlugin::activate(double sampleRate, uint32_t minFrameCount,
                                 uint32_t maxFrameCount) noexcept {
  reserveChannelBuffers(maxFrameCount);
  processor.prepareToPlay(sampleRate, minFrameCount, maxFrameCount);
  return true;
}

const void *LatticeClapPlugin::extension(const char *id) noexcept {
#if LATTICE_HAS_ARA_CLAP
  if (!strcmp(id, CLAP_EXT_ARA_PLUGINEXTENSION) && hasAraSupport()) {
    return &lattice_ara_plugin_extension;
  }
#endif

  return clap::helpers::Plugin<
      clap::helpers::MisbehaviourHandler::Ignore,
      clap::helpers::CheckingLevel::Maximal>::extension(id);
}

#if LATTICE_HAS_ARA_CLAP
bool LatticeClapPlugin::hasAraSupport() const noexcept {
  return getAraFactory() != nullptr;
}

const ARA::ARAFactory *LatticeClapPlugin::getAraFactory() const noexcept {
  auto *factory = processor.getAraFactory();
  return reinterpret_cast<const ARA::ARAFactory *>(factory);
}

const ARA::ARAPlugInExtensionInstance *
LatticeClapPlugin::bindToAraDocumentController(
    ARA::ARADocumentControllerRef documentControllerRef,
    ARA::ARAPlugInInstanceRoleFlags knownRoles,
    ARA::ARAPlugInInstanceRoleFlags assignedRoles) const noexcept {
  auto *instance = processor.bindToAraDocumentController(
      reinterpret_cast<void *>(documentControllerRef),
      static_cast<uint32_t>(knownRoles), static_cast<uint32_t>(assignedRoles));
  return reinterpret_cast<const ARA::ARAPlugInExtensionInstance *>(instance);
}
#endif

clap_process_status
LatticeClapPlugin::process(const clap_process *process) noexcept {
  if (isShuttingDown.load(std::memory_order_acquire))
    return CLAP_PROCESS_CONTINUE;
  InFlightGuard guard(inFlight);
  if (isShuttingDown.load(std::memory_order_acquire))
    return CLAP_PROCESS_CONTINUE;
  if (process->audio_outputs_count <= 0)
    return CLAP_PROCESS_CONTINUE;

  std::size_t blockSize = process->frames_count;

  // Update transport info from host
  if (process->transport) {
    lattice::TransportInfo transport;
    const clap_event_transport_t *t = process->transport;

    if (t->flags & CLAP_TRANSPORT_HAS_TEMPO) {
      transport.tempo = t->tempo;
      transport.tempoInc = t->tempo_inc;
    }

    if (t->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) {
      transport.songPosBeats = t->song_pos_beats;
      transport.barStart = t->bar_start;
      transport.barNumber = t->bar_number;
    }

    if (t->flags & CLAP_TRANSPORT_HAS_SECONDS_TIMELINE) {
      transport.songPosSeconds = t->song_pos_seconds;
    }

    if (t->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) {
      transport.timeSigNum = t->tsig_num;
      transport.timeSigDenom = t->tsig_denom;
    }

    if (t->flags & CLAP_TRANSPORT_IS_LOOP_ACTIVE) {
      transport.isLoopActive = true;
      transport.loopStartBeats = t->loop_start_beats;
      transport.loopEndBeats = t->loop_end_beats;
      transport.loopStartSeconds = t->loop_start_seconds;
      transport.loopEndSeconds = t->loop_end_seconds;
    }

    transport.isPlaying = (t->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
    transport.isRecording = (t->flags & CLAP_TRANSPORT_IS_RECORDING) != 0;

    processor.setTransportInfo(transport);
  }

  // Flatten every audio port into one contiguous array. The processor needs
  // to see the host's real channel counts: a host may supply fewer channels
  // than the CSD declares, or multiple buses (for example 2+2).
  if (silentInputScratch.size() < blockSize)
    silentInputScratch.resize(blockSize, 0.0f);
  if (silentOutputScratch.size() < blockSize)
    silentOutputScratch.resize(blockSize, 0.0f);

  inputChannelPointers.clear();
  outputChannelPointers.clear();

  uint32_t numInputs = 0;
  if (process->audio_inputs) {
    for (uint32_t port = 0; port < process->audio_inputs_count; ++port) {
      const auto &bus = process->audio_inputs[port];
      for (uint32_t channel = 0; channel < bus.channel_count; ++channel) {
        float *data = bus.data32 ? bus.data32[channel] : nullptr;
        inputChannelPointers.push_back(data ? data : silentInputScratch.data());
        ++numInputs;
      }
    }
  }

  uint32_t numOutputs = 0;
  if (process->audio_outputs) {
    for (uint32_t port = 0; port < process->audio_outputs_count; ++port) {
      const auto &bus = process->audio_outputs[port];
      for (uint32_t channel = 0; channel < bus.channel_count; ++channel) {
        float *data = bus.data32 ? bus.data32[channel] : nullptr;
        outputChannelPointers.push_back(data ? data : silentOutputScratch.data());
        ++numOutputs;
      }
    }
  }

  processor.processWithChannelCounts(
      inputChannelPointers.empty() ? nullptr : inputChannelPointers.data(),
      numInputs,
      outputChannelPointers.empty() ? nullptr : outputChannelPointers.data(),
      numOutputs, blockSize);

  // Handle parameter changes
  auto event = process->in_events;
  for (uint32_t i = 0; i < event->size(event); ++i) {
    auto nextEvent = event->get(event, i);
    if (nextEvent->space_id == CLAP_CORE_EVENT_SPACE_ID &&
        nextEvent->type == CLAP_EVENT_PARAM_VALUE) {
      auto p = reinterpret_cast<const clap_event_param_value *>(nextEvent);
      if (p->param_id < processor.getParameters().size()) {
        const auto& param = processor.getParameter(p->param_id);
        // Clamp to the declared parameter range before sending anywhere.
        // Hosts can send out-of-range values when a user types a number directly
        // into the DAW's parameter text field — the plugin receives a clamped
        // value via setParameter(), but the frontend must also see the clamped value.
        const double clampedValue = std::max(static_cast<double>(param.min),
                                             std::min(static_cast<double>(param.max), p->value));

        nlohmann::json j, h;
        j["command"] = "parameterChange";
        h["paramIdx"] = p->param_id;
        // p->value is in actual range (denormalized) since we report actual min/max to CLAP
        h["value"] = clampedValue;
        j["data"] = h;

        std::stringstream fullScript;
        // Wrap call with function name
        auto functionName = processor.getWebViewSendFunctionName();
        fullScript << "(function(m){"
                   << "var fn='" << functionName << "';"
                   << "if(typeof window[fn]==='function'){window[fn](m);}"
                   << "else{window.__latticePendingMessages=window.__"
                      "latticePendingMessages||[];window.__"
                      "latticePendingMessages.push({fn:fn,msg:m});}"
                   << "})(" << j.dump() << ")";
#ifdef LATTICE_LINUX

#else
        webviewMessageQueue.enqueue(fullScript.str());
#endif
        // Normalize the clamped value before sending to processor.setParameter()
        // since setParameter expects normalized values [0-1]
        double normalizedValue =
            param.toNormalised(clampedValue);
        sendParameterValueToHost(p->param_id, normalizedValue);
      }
    } else if (nextEvent->type == CLAP_EVENT_NOTE_ON ||
               nextEvent->type == CLAP_EVENT_NOTE_OFF ||
               nextEvent->type == CLAP_EVENT_NOTE_CHOKE) {
      const clap_event_note_t *noteEvent = (const clap_event_note_t *)nextEvent;

      // Map CLAP event types to NoteEvent::Type
      lattice::NoteEvent::Type type = {};

      switch (nextEvent->type) {
      case CLAP_EVENT_NOTE_ON:
        type = lattice::NoteEvent::Type::noteOn;
        break;
      case CLAP_EVENT_NOTE_OFF:
        type = lattice::NoteEvent::Type::noteOff;
        break;
      case CLAP_EVENT_NOTE_CHOKE:
        type = lattice::NoteEvent::Type::noteChoke;
        break;
      default:
        // Handle unexpected event types (optional)
        std::cerr << "Unexpected CLAP note event type: " << nextEvent->type
                  << std::endl;
        break;
      }

      processor.addNoteEvent({type, noteEvent->key, noteEvent->velocity,
                              noteEvent->note_id, noteEvent->header.time});
    } else if (nextEvent->type == CLAP_EVENT_MIDI) {
      std::cout << "MIDI Event" << std::endl;
    }
  }

  // Check shutdown flag before accessing queue to prevent race condition during
  // destruction
  if (!isShuttingDown.load(std::memory_order_acquire)) {
    // Handle parameter changes
    lattice::ParameterChange change;
    while (parameterChanges.try_dequeue(change)) {
      // ParameterChange.value is always normalized [0-1]
      // Convert to actual range before sending to CLAP host
      double denormalizedValue =
          processor.getParameter(change.paramId).fromNormalised(change.value);

      switch (change.type) {
      case lattice::ParamChangeType::GestureBegin:
        emitGestureBegin(change.paramId, process->out_events);
        break;

      case lattice::ParamChangeType::Value:
        emitValue(change.paramId, denormalizedValue, process->out_events);
        break;

      case lattice::ParamChangeType::GestureEnd:
        emitGestureEnd(change.paramId, process->out_events);
        break;

      case lattice::ParamChangeType::Complete:
        emitGestureBegin(change.paramId, process->out_events);
        emitValue(change.paramId, denormalizedValue, process->out_events);
        emitGestureEnd(change.paramId, process->out_events);
        break;
      }
    }

    // Handle output note events (MIDI output)
    lattice::OutputNoteEvent noteOut;
    while (outputNoteEvents.try_dequeue(noteOut)) {
      clap_event_note_t ev = {};
      ev.header.size = sizeof(ev);
      ev.header.time = noteOut.sampleOffset; // Sample-accurate timing
      ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
      ev.header.flags = 0;
      ev.note_id = noteOut.noteId;
      ev.port_index = 0;
      ev.channel = noteOut.channel;
      ev.key = noteOut.key;
      ev.velocity = noteOut.velocity;

      switch (noteOut.type) {
      case lattice::NoteEventType::noteOn:
        ev.header.type = CLAP_EVENT_NOTE_ON;
        break;
      case lattice::NoteEventType::noteOff:
        ev.header.type = CLAP_EVENT_NOTE_OFF;
        break;
      case lattice::NoteEventType::noteChoke:
        ev.header.type = CLAP_EVENT_NOTE_CHOKE;
        break;
      default:
        continue; // Skip undefined event types
      }

      process->out_events->try_push(process->out_events, &ev.header);
    }

    // Handle raw MIDI output events (CC, program change, pitch bend, etc.)
    lattice::RawMidiEvent midiOut;
    while (rawMidiEvents.try_dequeue(midiOut)) {
      clap_event_midi_t ev = {};
      ev.header.size = sizeof(ev);
      ev.header.time = midiOut.sampleOffset; // Sample-accurate timing
      ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
      ev.header.type = CLAP_EVENT_MIDI;
      ev.header.flags = 0;
      ev.port_index = 0;
      ev.data[0] = midiOut.data[0];
      ev.data[1] = midiOut.data[1];
      ev.data[2] = midiOut.data[2];

      process->out_events->try_push(process->out_events, &ev.header);
    }
  }

  // Fallback for hosts that don't support timer extension (e.g., AUv2 wrapper)
  // Request a main thread callback if we have pending webview messages
  if (usingCallbackFallback && webviewMessageQueue.peek() != nullptr) {
    // Queue has messages, request callback to process them on main thread
    if (auto *host = _host.host()) {
      host->request_callback(host);
    }
  }

  return CLAP_PROCESS_CONTINUE;
}

void LatticeClapPlugin::emitGestureBegin(
    clap_id paramId, const clap_output_events_t *outEvents) {
  clap_event_param_gesture ev = {};
  ev.header.size = sizeof(ev);
  ev.header.time = 0;
  ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  ev.header.type = CLAP_EVENT_PARAM_GESTURE_BEGIN;
  ev.header.flags = 0;
  ev.param_id = paramId;
  outEvents->try_push(outEvents, (const clap_event_header_t *)&ev);
}

void LatticeClapPlugin::emitGestureEnd(clap_id paramId,
                                       const clap_output_events_t *outEvents) {
  clap_event_param_gesture ev = {};
  ev.header.size = sizeof(ev);
  ev.header.time = 0;
  ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  ev.header.type = CLAP_EVENT_PARAM_GESTURE_END;
  ev.header.flags = 0;
  ev.param_id = paramId;
  outEvents->try_push(outEvents, (const clap_event_header_t *)&ev);
}

void LatticeClapPlugin::emitValue(clap_id paramId, double value,
                                  const clap_output_events_t *outEvents) {
  clap_event_param_value ev = {};
  ev.header.size = sizeof(ev);
  ev.header.time = 0;
  ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  ev.header.type = CLAP_EVENT_PARAM_VALUE;
  ev.header.flags = 0;
  ev.param_id = paramId;
  ev.value = value;
  ev.note_id = -1;
  ev.channel = -1;
  ev.key = -1;
  ev.port_index = -1;
  outEvents->try_push(outEvents, (const clap_event_header_t *)&ev);
}

bool LatticeClapPlugin::guiIsApiSupported(const char *api,
                                          bool /*isFloating*/) noexcept {
  // We support embedded and floating windows
  return strcmp(api, CLAP_WINDOW_API_WIN32) == 0 ||
         strcmp(api, CLAP_WINDOW_API_COCOA) == 0 ||
         strcmp(api, CLAP_WINDOW_API_X11) == 0;
}

void LatticeClapPlugin::sendParameterValueToHost(clap_id paramId,
                                                 double value) const noexcept {
  // checkMainThread();

  if (auto *host = _host.host()) {
    if (auto *params = (const clap_host_params *)host->get_extension(
            host, CLAP_EXT_PARAMS)) {
      double currentValue =
          processor.getParameterValue(paramId); // Assuming you have a getter
      if (currentValue != value) { // Only update if the value has changed
        processor.setParameter(paramId, value); // Update the processor's state
        params->request_flush(host);            // Request a flush
      }
    }
  }
}

void LatticeClapPlugin::startTimer() {
  usingHostTimer = false;
  usingCallbackFallback = false;

  if (auto *host = _host.host()) {
    if (auto *timerSupport =
            (const clap_host_timer_support *)host->get_extension(
                host, CLAP_EXT_TIMER_SUPPORT)) {
      // Request timer callback every 16ms (~60fps)
      if (timerSupport->register_timer(host, 16, &timerId)) {
        usingHostTimer = true;
        lattice::logDebug << "Timer registered with ID: " << timerId;
      } else {
        lattice::logDebug << "Failed to register timer";
      }
    } else {
      lattice::logDebug << "Host does not support timer extension";
    }
  }

  // If timer registration failed, use callback fallback
  if (!usingHostTimer) {
    usingCallbackFallback = true;
    lattice::logDebug << "Using host callback fallback for webview messages";
  }
}

void LatticeClapPlugin::stopTimer() {
  if (timerId != CLAP_INVALID_ID) {
    if (auto *host = _host.host()) {
      if (auto *timerSupport =
              (const clap_host_timer_support *)host->get_extension(
                  host, CLAP_EXT_TIMER_SUPPORT)) {
        timerSupport->unregister_timer(host, timerId);
        timerId = CLAP_INVALID_ID;
      }
    }
  }

  usingHostTimer = false;
  usingCallbackFallback = false;
}

//========================================================================================
// Temporary file creation for Linux
//========================================================================================
std::string LatticeClapPlugin::createTempFile(const char *path) {
#ifdef LATTICE_LINUX
  // Allocate memory for the temporary file name
  char *temp_filename =
      new char[strlen(path) + 1]; // +1 for the null terminator
  std::strcpy(temp_filename, path);

  // Create a temporary file
  int fd = mkstemp(temp_filename); // Creates and opens the file
  if (fd == -1) {
    delete[] temp_filename; // Clean up the allocated memory
    throw std::runtime_error("Failed to create temporary file");
  }

  // Write binary data to the file
  std::string decoded_binary = lattice::Base64::decode(webview_binary);
  auto data_size =
      decoded_binary.size(); // Use the size of the string, not strlen
  if (write(fd, decoded_binary.data(), data_size) !=
      static_cast<ssize_t>(data_size)) {
    close(fd);
    unlink(temp_filename);  // Clean up
    delete[] temp_filename; // Clean up the allocated memory
    throw std::runtime_error("Failed to write to temporary file");
  }

  // Mark the file as executable
  if (chmod(temp_filename, S_IRWXU) == -1) { // Read, write, execute by owner
    close(fd);
    unlink(temp_filename);  // Clean up
    delete[] temp_filename; // Clean up the allocated memory
    throw std::runtime_error("Failed to make file executable");
  }

  // Close the file
  close(fd);

  // Save the full path
  std::string full_path(temp_filename);

  // Clean up the allocated memory
  delete[] temp_filename;

  return full_path;
#endif
  return "";
}

bool LatticeClapPlugin::guiCreate(const char * /*api*/,
                                  bool /*isFloating*/) noexcept {
  // Reset the per-view scale state. The display scale can change between
  // editor opens (or the editor can move to a monitor with a different DPI), so
  // the scale must be re-derived for each new view rather than reusing a value
  // cached from a previous one.
  hostScale = 1.0;
  hostScaleProvided = false;
  osScale = 0.0;

#ifdef LATTICE_LINUX
  currentWidth = static_cast<uint32_t>(processor.getEditorWidth());
  currentHeight = static_cast<uint32_t>(processor.getEditorHeight());
  physicalWidth = currentWidth;
  physicalHeight = currentHeight;
  sizeSetByHost = false;
  auto resourceDir = processor.getMountPoint().empty()
                         ? lattice::File::getResourceDirFromBundle()
                         : processor.getMountPoint();
  htmlMntPoint = "file://" + lattice::File::joinPath(resourceDir, "index.html");
  startTimer();
  return true;
#else
  // The editor size is in logical (CSS) pixels, so store it as such and work
  // out the physical size that the host needs to know about.
  currentWidth = static_cast<uint32_t>(processor.getEditorWidth());
  currentHeight = static_cast<uint32_t>(processor.getEditorHeight());
  sizeSetByHost = false;
  physicalWidth = toPhysical(currentWidth);
  physicalHeight = toPhysical(currentHeight);

  try {

    startTimer();
    choc::ui::WebView::Options options;
    options.enableDebugMode = true;
    options.acceptsFirstMouseClick = true;
    // Avoid a flash of white while the webview is loading its content: give
    // the webview a transparent default background so the host window shows
    // through until the form paints itself. On macOS this disables WKWebView's
    // default white background; on Windows it sets WebView2's default
    // background to transparent (see the WEBVIEW2_DEFAULT_BACKGROUND_COLOR
    // environment variable below for the flicker-free path).
    options.transparentBackground = true;
    options.webviewIsReady = [&](choc::ui::WebView &wv) {
      // Add JavaScript interface for parameter control
      wv.bind("sendMessageFromUI",
              [this](const choc::value::ValueView &args) -> choc::value::Value {
                nlohmann::json j =
                    nlohmann::json::parse(choc::json::toString(args));
                processor.onMessageFromWebView(j);
                // Return a success value to resolve the promise in JavaScript
                return choc::value::Value(true);
              });

      // Add JavaScript interface for keyboard passthrough control
      // Call from frontend: window.consumeKeypresses(true) to capture keys in
      // webview Call window.consumeKeypresses(false) to pass keys through to
      // DAW
      wv.bind("consumeKeypresses",
              [this](const choc::value::ValueView &args) -> choc::value::Value {
                if (args.isArray() && args.size() > 0) {
                  bool consume = args[0].getWithDefault<bool>(false);
                  setConsumeKeypresses(consume);
                }
                return choc::value::Value(true);
              });

#if LATTICE_WINDOWS
      // Forward key events from the webview to the DAW host window.
      // Called from JS: window.sendKeyEventToHost(msgType, keyCode)
      // where msgType is WM_KEYDOWN (0x100), WM_KEYUP (0x101), etc.
      // and keyCode is the Win32 virtual key code (matches e.keyCode in JS).
      wv.bind("sendKeyEventToHost",
              [this](const choc::value::ValueView &args) -> choc::value::Value {
                if (!consumeKeypresses.load(std::memory_order_relaxed) &&
                    parentWindow) {
                  if (args.isArray() && args.size() >= 2) {
                    UINT msgType =
                        static_cast<UINT>(args[0].getWithDefault<int64_t>(0));
                    WPARAM vkCode =
                        static_cast<WPARAM>(args[1].getWithDefault<int64_t>(0));
                    HWND target = ::GetAncestor(parentWindow, GA_ROOT);
                    if (!target)
                      target = parentWindow;
                    ::PostMessage(target, msgType, vkCode, 0);
                    // lattice::logDebug << "KeyboardHandler: forwarding
                    // keyCode=" << vkCode
                    //                   << " msg=0x" << std::hex << msgType
                    //                   << " to DAW window=" << (void*)target;
                  }
                }
                return choc::value::Value(true);
              });
#endif

      // Temporary override to handle synchronous calls before this->webview is
      // assigned
      auto originalSetHtml = processor.setWebViewHtml;
      processor.setWebViewHtml = [&](const std::string &html) {
        wv.setHTML(html);
      };

#if LATTICE_WINDOWS
      // Windows WebView2 limitation: fetchResource is not called for subsequent
      // resources when using navigate() with custom protocols or setHTML()
      //
      // This code inlines JavaScript modules to work around this limitation.
      //
      // BUNDLER COMPATIBILITY: This code is compatible with webpack, esbuild,
      // Rollup, etc. If using a bundler:
      //   - Configure it to inline all JavaScript into the HTML (no external
      //   .js files)
      //   - If the bundle has no import statements, this code safely passes it
      //   through unchanged
      //   - Avoid external <script src="bundle.js"> as those won't load due to
      //   the WebView2 limitation

      auto resourceDir = processor.getMountPoint().empty()
                             ? lattice::File::getResourceDirFromBundle()
                             : processor.getMountPoint();

      try {
        auto htmlPath = lattice::File::joinPath(resourceDir, "index.html");
        auto htmlContent = lattice::File::getFileAsString(htmlPath);

        // Find and process all <script type="module"> tags with imports
        size_t scriptStart = 0;
        while ((scriptStart = htmlContent.find("<script type=\"module\">",
                                               scriptStart)) !=
               std::string::npos) {
          size_t scriptContentStart =
              scriptStart + 22; // Length of "<script type=\"module\">"
          size_t scriptEnd = htmlContent.find("</script>", scriptContentStart);

          if (scriptEnd == std::string::npos)
            break;

          std::string scriptContent = htmlContent.substr(
              scriptContentStart, scriptEnd - scriptContentStart);

          // Find import statements - if loading bundled html, there should not
          size_t importPos = 0;
          std::string modifiedScript = scriptContent;

          while ((importPos = modifiedScript.find("import {", importPos)) !=
                 std::string::npos) {
            size_t fromPos = modifiedScript.find("} from '", importPos);
            if (fromPos == std::string::npos) {
              fromPos = modifiedScript.find("} from \"", importPos);
            }

            if (fromPos != std::string::npos) {
              size_t pathStart = fromPos + 8; // Length of "} from '"
              size_t pathEnd = modifiedScript.find("'", pathStart);
              if (pathEnd == std::string::npos) {
                pathEnd = modifiedScript.find("\"", pathStart);
              }

              if (pathEnd != std::string::npos) {
                std::string importPath =
                    modifiedScript.substr(pathStart, pathEnd - pathStart);

                // Remove ./ prefix if present
                if (importPath.substr(0, 2) == "./") {
                  importPath = importPath.substr(2);
                }

                // Read the imported file
                auto importFullPath =
                    lattice::File::joinPath(resourceDir, importPath);
                if (lattice::File::exists(importFullPath)) {
                  auto importedContent =
                      lattice::File::getFileAsString(importFullPath);

                  // Remove the import line
                  size_t importLineEnd = modifiedScript.find(";", pathEnd);
                  if (importLineEnd != std::string::npos) {
                    modifiedScript.erase(importPos,
                                         importLineEnd - importPos + 1);

                    // Insert the imported content at the top of the script
                    modifiedScript = importedContent + "\n" + modifiedScript;

                    lattice::logDebug << "Inlined module: " << importPath;
                  }
                }

                importPos = pathEnd;
              } else {
                break;
              }
            } else {
              break;
            }
          }

          // Replace the original script content with modified version
          htmlContent.replace(scriptContentStart,
                              scriptEnd - scriptContentStart, modifiedScript);

          scriptStart = scriptEnd;
        }

        wv.setHTML(htmlContent);
        lattice::logDebug
            << "Loaded HTML with inlined modules for Windows WebView2";
      } catch (const std::exception &e) {
        lattice::logDebug << "ERROR loading/inlining HTML: " << e.what();
        // Fallback to navigate
        wv.navigate("choc://app/");
      }
#else
      wv.navigate("choc://app/");
#endif

      processor.onWebViewIsReady();

      // Flush any queued messages immediately once page load completes.
      processWebviewMessages();

      // Restore original handler that uses this->webview
      processor.setWebViewHtml = originalSetHtml;
    };

    options.fetchResource = [this](const std::string &path) {
      choc::ui::WebView::Options::Resource resource;
      auto resourceDir = processor.getMountPoint().empty()
                             ? lattice::File::getResourceDirFromBundle()
                             : processor.getMountPoint();

      if (path == "/" || path == "/index.html") {
        auto res = lattice::File::getFileAsString(
            lattice::File::joinPath(resourceDir, "index.html"));
        resource.data = std::vector<uint8_t>(res.begin(), res.end());
        resource.mimeType = "text/html";
        return resource;
      }

      // Clean the path - remove leading slash if present
      std::string cleanPath = path;
      if (!cleanPath.empty() && cleanPath[0] == '/') {
        cleanPath = cleanPath.substr(1);
      }

      // Strip query parameters (e.g., cache-busting timestamps)
      size_t queryPos = cleanPath.find('?');
      if (queryPos != std::string::npos) {
        cleanPath = cleanPath.substr(0, queryPos);
      }

      auto fullPath = lattice::File::joinPath(resourceDir, cleanPath);

      // Check if file exists before trying to load it
      if (!lattice::File::exists(fullPath)) {
        lattice::logDebug << "Resource not found: " << fullPath;
        return choc::ui::WebView::Options::Resource{}; // Return empty for
                                                       // missing files
      }

      auto res = lattice::File::getFileAsString(fullPath);
      resource.data = std::vector<uint8_t>(res.begin(), res.end());
      resource.mimeType = lattice::File::getMimeType(cleanPath);
      return resource;
    };

#if LATTICE_WINDOWS
    // WebView2 flashes white before the put_DefaultBackgroundColor API call
    // (made by choc's transparentBackground path) takes effect. Setting the
    // colour via the WEBVIEW2_DEFAULT_BACKGROUND_COLOR environment variable
    // instead is read once at WebView2 environment creation, which avoids the
    // flash entirely. Use a fully transparent background (alpha 0) to match the
    // plugin's transparent form default. Alpha is encoded first: AARRGGBB.
    SetEnvironmentVariableA("WEBVIEW2_DEFAULT_BACKGROUND_COLOR", "00000000");
#endif

    webview = std::make_unique<choc::ui::WebView>(options);

    if (!webview) {
      lattice::logDebug << "WebView is null";
      return false;
    }

    return true;

  } catch (const std::exception &e) {
    std::cerr << "Exception in guiCreate: " << e.what() << std::endl;
    return false;
  } catch (...) {
    std::cerr << "Unknown exception in guiCreate" << std::endl;
    return false;
  }

#endif
}

void LatticeClapPlugin::guiDestroy() noexcept {
  processor.onWebViewClosed();
#ifdef LATTICE_LINUX

  nlohmann::json message;
  message["command"] = "Closed";
  message["data"] = "";
  memoryQueue.sendToChild(message);
  usleep(50000);
#else
  webview.reset();
  stopTimer();
#endif
}

bool LatticeClapPlugin::guiSetScale(double scale) noexcept {
#if LATTICE_WINDOWS
  // The host is telling us the absolute GUI scaling factor. Store it so that
  // the editor window can be sized in physical pixels which match what the
  // host expects on high DPI displays.
  hostScale = (scale > 0.0) ? scale : 1.0;
  hostScaleProvided = true;

  // Re-apply the size with the new scale factor so the window follows the
  // host straight away (hosts may call set_scale after the view is shown).
  applyScaledSize();
#else
  // The macOS and Linux window APIs work in logical pixels, so there is no
  // scaling to apply here.
  (void)scale;
#endif

  return true;
}

double LatticeClapPlugin::getEffectiveScale() const {
#if LATTICE_WINDOWS
  // The OS reported scale factor is looked up lazily and then cached, since
  // the DPI of the host's editor frame does not change while the view is
  // alive (hosts tell us about that via set_scale).
  auto osScaleValue = [this]() {
    if (osScale <= 0.0)
      osScale = queryOSScale();

    return osScale;
  };

  // Preference is taken from the processor so that hosts/apps can opt in to
  // using the OS reported DPI instead of the host supplied value.
  if (processor.getScaleSource() == lattice::Processor::ScaleSource::OS)
    return osScaleValue();

  // Prefer the host supplied scale factor. If the host never sent one, fall
  // back to the OS reported scale so that the UI still lines up with the
  // rest of the host UI on high DPI displays.
  if (hostScaleProvided)
    return hostScale;

  return osScaleValue();
#else
  return 1.0;
#endif
}

double LatticeClapPlugin::queryOSScale() const {
#if LATTICE_WINDOWS
  // Ask Windows for the DPI of the parent window (the host's editor frame).
  // GetDpiForWindow() is only available on Windows 10 1607 and later, so
  // resolve it dynamically and fall back to 1.0 if it is unavailable.
  HWND target = parentWindow;

  if (target == nullptr && webview)
    target = static_cast<HWND>(webview->getViewHandle());

  if (target != nullptr) {
    using GetDpiForWindowFn = UINT(WINAPI *)(HWND);
    static auto getDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(
        ::GetProcAddress(::GetModuleHandleW(L"user32.dll"),
                         "GetDpiForWindow"));

    if (getDpiForWindow != nullptr) {
      UINT dpi = getDpiForWindow(target);
      if (dpi > 0)
        return static_cast<double>(dpi) / 96.0;
    }
  }

  // No window handle is available yet. This happens on the first open during
  // the initial get_size() call, which occurs before set_parent() hands us the
  // host's editor frame. Falling back to the system DPI keeps the initial
  // window size correct on high DPI displays instead of defaulting to 1.0
  // (which made the editor open smaller than the host UI on first open, and
  // only look right on subsequent opens once the scale was cached).
  //
  // This is exact for single-monitor setups and a reasonable first guess on
  // multi-monitor setups; once the host frame is attached the real per-monitor
  // DPI is re-queried via GetDpiForWindow above.
  using GetDpiForSystemFn = UINT(WINAPI *)();
  static auto getDpiForSystem = reinterpret_cast<GetDpiForSystemFn>(
      ::GetProcAddress(::GetModuleHandleW(L"user32.dll"),
                       "GetDpiForSystem"));

  if (getDpiForSystem != nullptr) {
    UINT dpi = getDpiForSystem();
    if (dpi > 0)
      return static_cast<double>(dpi) / 96.0;
  }
#endif
  return 1.0;
}

uint32_t LatticeClapPlugin::toPhysical(uint32_t logicalSize) const {
  const double scale = getEffectiveScale();
  if (scale <= 0.0)
    return logicalSize;

  return static_cast<uint32_t>(std::lround(logicalSize * scale));
}

uint32_t LatticeClapPlugin::toLogical(uint32_t physicalSize) const {
  const double scale = getEffectiveScale();
  if (scale <= 0.0)
    return physicalSize;

  return static_cast<uint32_t>(std::lround(physicalSize / scale));
}

void LatticeClapPlugin::applyScaledSize() {
  sizeSetByHost = false;
  physicalWidth = toPhysical(currentWidth);
  physicalHeight = toPhysical(currentHeight);

  // Push the new physical size out to the native window and let the web UI
  // know that it needs to reflow.
  resizeWindowTo(physicalWidth, physicalHeight);
}

bool LatticeClapPlugin::guiSetSize(uint32_t width, uint32_t height) noexcept {
  // CLAP uses physical pixels for the win32/x11 window APIs, so the size
  // coming in from the host is already in physical pixels. Keep the logical
  // (CSS) size around as well since that is what the web UI works in.
  physicalWidth = width;
  physicalHeight = height;
  currentWidth = toLogical(width);
  currentHeight = toLogical(height);
  sizeSetByHost = true;

  return resizeWindowTo(width, height);
}

bool LatticeClapPlugin::resizeWindowTo(uint32_t width, uint32_t height) noexcept {
#ifdef LATTICE_LINUX
  // TODO: Send resize message to Linux webview process
  return true;
#elif LATTICE_WINDOWS
  if (!webview)
    return false;

  // Resize the webview window to match the new size
  auto *child = static_cast<HWND>(webview->getViewHandle());
  if (child) {
    ::SetWindowPos(child, NULL, 0, 0, width, height,
                   SWP_NOZORDER | SWP_NOMOVE | SWP_FRAMECHANGED);
    ::InvalidateRect(child, NULL, false);

    // Trigger a resize event in JavaScript so the page knows to reflow
    std::string resizeScript = "window.dispatchEvent(new Event('resize'));";
    webview->evaluateJavascript(
        resizeScript,
        [](const std::string &error, const choc::value::ValueView &) {
          if (!error.empty()) {
            lattice::logDebug << "Resize event dispatch error: " << error;
          }
        });

    return true;
  }
  return false;
#elif LATTICE_MACOS
  if (!webview)
    return false;

  // Resize the webview's NSView using platform-specific helper
  void *viewHandle = webview->getViewHandle();
  if (viewHandle) {
    bool success = resizeView(viewHandle, width, height);
    if (success) {
      // Trigger a resize event in JavaScript so the page knows to reflow
      // This allows CSS and JavaScript to respond to the new viewport size
      std::string resizeScript = "window.dispatchEvent(new Event('resize'));";
      webview->evaluateJavascript(
          resizeScript,
          [](const std::string &error, const choc::value::ValueView &) {
            if (!error.empty()) {
              lattice::logDebug << "Resize event dispatch error: " << error;
            }
          });
    }
    return success;
  }
  return false;
#else
  return webview != nullptr;
#endif
}

bool LatticeClapPlugin::guiGetSize(uint32_t *width, uint32_t *height) noexcept {
  // Report the size in physical pixels, which is what CLAP expects for the
  // win32 and x11 window APIs. The size is recalculated here since the scale
  // factor may only have become known after the view was created (hosts
  // either send us their scale factor or we work it out from the OS).
  if (!sizeSetByHost) {
    physicalWidth = toPhysical(currentWidth);
    physicalHeight = toPhysical(currentHeight);
  }

  *width = physicalWidth;
  *height = physicalHeight;
  return true;
}

bool LatticeClapPlugin::guiShow() noexcept {
#ifdef LATTICE_LINUX
  nlohmann::json message;
  message["command"] = "LoadUrl";
  message["data"] = htmlMntPoint;
  memoryQueue.sendToChild(message);
  usleep(50000);
  return true;
#else
  return webview != nullptr;
#endif
}

bool LatticeClapPlugin::guiHide() noexcept {
#ifdef LATTICE_LINUX
  return true;
#else
  return webview != nullptr;
#endif
}

bool LatticeClapPlugin::guiSetParent(const clap_window *window) noexcept {
  try {
#if LATTICE_WINDOWS
    if (!webview)
      return false;

    if (strcmp(window->api, CLAP_WINDOW_API_WIN32) == 0) {
      auto *child = static_cast<HWND>(webview->getViewHandle());
      auto *parent = static_cast<::HWND>(window->win32);

      // The choc HWND's window class has no background brush, so it paints the
      // raw (white) window background while WebView2 is still cold-starting.
      // Give it a brush matching the editor's background colour so the
      // pre-content flash matches the editor instead of white/black. choc
      // registers a unique class per webview, so this only affects this
      // instance.
      auto hexToColour = [](const std::string& s) -> COLORREF {
        std::string hex = s;
        if (!hex.empty() && hex.front() == '#')
          hex.erase(hex.begin());
        auto nibble = [](char c) -> int {
          if (c >= '0' && c <= '9') return c - '0';
          if (c >= 'a' && c <= 'f') return c - 'a' + 10;
          if (c >= 'A' && c <= 'F') return c - 'A' + 10;
          return 0;
        };
        if (hex.size() >= 6)
          return RGB(nibble(hex[0]) * 16 + nibble(hex[1]),
                     nibble(hex[2]) * 16 + nibble(hex[3]),
                     nibble(hex[4]) * 16 + nibble(hex[5]));
        return RGB(0x00, 0x4c, 0x6b); // default editor colour
      };

      HBRUSH editorBrush =
          ::CreateSolidBrush(hexToColour(processor.getEditorBackgroundColour()));
      ::SetClassLongPtr(child, GCLP_HBRBACKGROUND,
                        reinterpret_cast<LONG_PTR>(editorBrush));

      // Store parent window for key forwarding via sendKeyEventToHost JS
      // binding, and for querying the OS DPI scale factor.
      parentWindow = parent;

      // Pick up the DPI scale factor of the host's editor frame. This is
      // used as a fallback for hosts that never send us a scale factor.
      osScale = queryOSScale();

      // Embed the child window, size it to the editor's physical size (NOT the
      // parent's client rect, which is a small placeholder in hosts like
      // Ableton Live 10), and show it.
      ::SetWindowPos(child, NULL, 0, 0, static_cast<int>(physicalWidth),
                     static_cast<int>(physicalHeight),
                     SWP_NOZORDER | SWP_SHOWWINDOW | SWP_FRAMECHANGED);

      ::InvalidateRect(child, NULL, false);
      ::SetWindowLongPtrW(child, GWL_STYLE, WS_CHILD);
      ::SetParent(child, parent);
      ::ShowWindow(child, SW_SHOW);

      // NOTE: do not adopt the parent's client-rect size here. Some hosts
      // (notably Ableton Live 10) hand set_parent a small placeholder window
      // before they have sized the editor, and adopting it would overwrite the
      // real editor size and lock the plugin to the placeholder. guiGetSize()
      // keeps reporting the editor size, and the host resizes via set_size.

      return true;
    }
#elif LATTICE_MACOS
    if (!webview)
      return false;

    if (strcmp(window->api, CLAP_WINDOW_API_COCOA) == 0) {
      void *parent = window->cocoa;
      void *child = webview->getViewHandle();
      bool result = attachViewToParent(child, parent);
      return result;
    }
#elif LATTICE_LINUX
    if (strcmp(window->api, CLAP_WINDOW_API_X11) == 0) {
      // Convert parameters to strings
      std::ostringstream x11WindowIdStr, xStr, yStr, widthStr, heightStr,
          scaleStr;
      x11WindowIdStr << reinterpret_cast<unsigned long>(window->x11);
      xStr << 0;
      yStr << 0;
      widthStr << processor.getEditorWidth();
      heightStr << processor.getEditorHeight();
      ;
      scaleStr << 1;
      std::string isTransparentStr = "true";
      std::string enableDevToolsStr = "true";

      // Fork process
      webviewPid = fork();

      if (webviewPid == 0) {

        std::vector<std::string> stringArgs = {webviewProcessPath,
                                               x11WindowIdStr.str(),
                                               "/lattice_" +
                                                   instanceMap.getInstanceId(),
                                               xStr.str(),
                                               yStr.str(),
                                               widthStr.str(),
                                               heightStr.str(),
                                               scaleStr.str(),
                                               isTransparentStr,
                                               enableDevToolsStr};

        std::vector<const char *> args;
        for (const auto &arg : stringArgs)
          args.push_back(arg.c_str());

        usleep(10000);
        args.push_back(nullptr); // Null terminator for exec
        lattice::logInfo << "Webview process Name:" << args[0];
        execv(args[0], const_cast<char *const *>(args.data()));
        perror(args[0]); // Print error if exec fails
        // now kill the process that started the webview...
        exit(1);
      }

      if (webviewPid < 0) {
        lattice::logDebug << "Fork failed";
        return false;
      }
      return true;
    }
#endif

    return false;
  } catch (const std::exception &e) {
    return false;
  }
}

void LatticeClapPlugin::onTimer(clap_id /*timerId*/) noexcept {
  // This is called on the main thread by the host
  processWebviewMessages();
}

void LatticeClapPlugin::onMainThread() noexcept {
  // This is called on the main thread by the host in response to
  // request_callback() Used as fallback when timer extension is not supported
  processWebviewMessages();
}

void LatticeClapPlugin::processWebviewMessages() {
#if !defined(LATTICE_LINUX)
  if (!webview)
    return;
#endif

#ifdef LATTICE_LINUX
  // Read messages sent from the webview JS (child → host direction)
  nlohmann::json incomingMsg;
  while (memoryQueue.receiveFromChild(incomingMsg)) {
    try {
      processor.onMessageFromWebView(incomingMsg);
    } catch (const std::exception &e) {
      lattice::logError << "Exception in onMessageFromWebView: " << e.what();
    } catch (...) {
      lattice::logError << "Unknown exception in onMessageFromWebView";
    }
  }
#endif

  std::string script;

  // Deduplicate messages by extracting paramIdx from parameterChange messages
  // This prevents lag from processing redundant updates during rapid parameter
  // changes
  std::unordered_map<int, std::string> latestParamChanges;
  std::vector<std::string> otherMessages;

  while (webviewMessageQueue.try_dequeue(script)) {
    // Try to parse as JSON to check if it's a parameterChange message
    try {
      // Extract the JSON part from the function call: functionName({"command":
      // ...})
      size_t openParen = script.find('(');
      size_t closeParen = script.rfind(')');

      if (openParen != std::string::npos && closeParen != std::string::npos &&
          closeParen > openParen) {
        std::string jsonPart =
            script.substr(openParen + 1, closeParen - openParen - 1);
        auto j = nlohmann::json::parse(jsonPart);

        // Check if this is a parameterChange message
        if (j.contains("command") && j["command"] == "parameterChange" &&
            j.contains("data") && j["data"].contains("paramIdx")) {
          int paramIdx = j["data"]["paramIdx"];
          // Keep only the latest message for each paramIdx
          latestParamChanges[paramIdx] = script;
        } else {
          // Not a parameterChange, process immediately
          otherMessages.push_back(script);
        }
      } else {
        // Can't parse, process immediately
        otherMessages.push_back(script);
      }
    } catch (...) {
      // Parse failed, process immediately
      otherMessages.push_back(script);
    }
  }

  // Process non-parameterChange messages first
  for (const auto &msg : otherMessages) {
#ifdef LATTICE_LINUX
    nlohmann::json linuxMsg;
    linuxMsg["command"] = "EvaluateJS";
    linuxMsg["data"] = msg;
    memoryQueue.sendToChild(linuxMsg);
#else
    webview->evaluateJavascript(
        msg, [](const std::string &error,
                const choc::value::ValueView & /*result*/) {
          if (!error.empty()) {
            lattice::logDebug << "JavaScript Error: " << error;
          }
        });
#endif
  }

  // Then process only the latest parameterChange for each parameter
  for (const auto &[paramIdx, msg] : latestParamChanges) {
#ifdef LATTICE_LINUX
    nlohmann::json linuxMsg;
    linuxMsg["command"] = "EvaluateJS";
    linuxMsg["data"] = msg;
    memoryQueue.sendToChild(linuxMsg);
#else
    webview->evaluateJavascript(
        msg, [](const std::string &error,
                const choc::value::ValueView & /*result*/) {
          if (!error.empty()) {
            lattice::logDebug << "JavaScript Error: " << error;
          }
        });
#endif
  }
}
