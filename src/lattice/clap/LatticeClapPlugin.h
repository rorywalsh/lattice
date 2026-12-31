#pragma once

#include "../LatticeStructs.h"
#include "../LatticeUtils.h"
#include <deque>
#include <memory>

#include "choc/platform/choc_DisableAllWarnings.h"
#include <clap/ext/gui.h>
#include <clap/ext/timer-support.h>
#include <clap/helpers/host-proxy.hxx>
#include <clap/helpers/plugin.hxx>

#if __has_include(<ARA_API/ARACLAP.h>)
#include <ARA_API/ARACLAP.h>
#define LATTICE_HAS_ARA_CLAP 1
#else
#define LATTICE_HAS_ARA_CLAP 0
#endif

#include "choc/platform/choc_ReenableAllWarnings.h"
#include <readerwriterqueue.h>
#if !defined(LATTICE_LINUX)
#include "choc/gui/choc_WebView.h"
#include <clap/events.h>
#include <clap/ext/params.h>
#else
#include "../LatticeMemoryQueue.h"
#include "choc/text/choc_Files.h"
#endif

// Forward declare lattice::Processor
// and LatticeClapPlugin
class LatticeClapPlugin;

namespace lattice {
class Processor;
}

using pluginType = LatticeClapPlugin;

class LatticeClapPlugin
    : public clap::helpers::Plugin<clap::helpers::MisbehaviourHandler::Ignore,
                                   clap::helpers::CheckingLevel::Maximal> {

public:
  LatticeClapPlugin(const clap_host *host, lattice::Processor &processor);
  // Owning constructor: the plugin deletes the processor in its destructor.
  LatticeClapPlugin(const clap_host *host,
                    std::unique_ptr<lattice::Processor> processor);
  ~LatticeClapPlugin() override;

  bool audioPortsInfo(uint32_t index, bool isInput,
                      clap_audio_port_info *info) const noexcept override;
  bool paramsInfo(uint32_t paramIndex,
                  clap_param_info *info) const noexcept override;
  bool notePortsInfo(uint32_t index, bool isInput,
                     clap_note_port_info *info) const noexcept override;

  uint32_t paramsCount() const noexcept override;
  uint32_t audioPortsCount(bool /*isInput*/) const noexcept override;

  uint32_t notePortsCount(bool /*isInput*/) const noexcept override {
    return 1; // Both input and output note ports
  }

  bool stateSave(const clap_ostream *ostream) noexcept override;
  bool stateLoad(const clap_istream *stream) noexcept override;

  bool implementsState() const noexcept override { return true; }

  bool implementsParams() const noexcept override { return true; }

  bool implementsNotePorts() const noexcept override { return true; }
  bool implementsAudioPorts() const noexcept override { return true; }

  // Audio ports config extension — lets the host offer the user a channel-layout picker
  bool implementsAudioPortsConfig() const noexcept override { return true; }
  uint32_t audioPortsConfigCount() const noexcept override;
  bool audioPortsGetConfig(uint32_t index, clap_audio_ports_config *config) const noexcept override;
  bool audioPortsSetConfig(clap_id configId) noexcept override;

  // configurable-audio-ports: lets AU/VST3 wrappers probe and select one of the
  // named configurations registered from channelConfig.
  bool implementsConfigurableAudioPorts() const noexcept override { return true; }
  bool configurableAudioPortsCanApplyConfiguration(
      const clap_audio_port_configuration_request_t *requests,
      uint32_t requestCount) const noexcept override;
  bool configurableAudioPortsApplyConfiguration(
      const clap_audio_port_configuration_request_t *requests,
      uint32_t requestCount) noexcept override;

  bool paramsValue(clap_id paramId, double *value) noexcept override;
  bool paramsValueToText(clap_id paramId, double value, char *display,
                         uint32_t size) noexcept override;
  bool paramsTextToValue(clap_id paramId, const char *display,
                         double *value) noexcept override;
  bool activate(double sampleRate, uint32_t, uint32_t) noexcept override;
  const void *extension(const char *id) noexcept override;

  // --- Helper functions ---
  void emitGestureBegin(clap_id paramId, const clap_output_events_t *outEvents);
  void emitGestureEnd(clap_id paramId, const clap_output_events_t *outEvents);
  void emitValue(clap_id paramId, double value,
                 const clap_output_events_t *outEvents);

  clap_process_status process(const clap_process *process) noexcept override;

  // Add GUI implementation
  bool implementsGui() const noexcept override { return true; }
  bool guiIsApiSupported(const char *api, bool isFloating) noexcept override;
  bool guiCreate(const char *api, bool isFloating) noexcept override;
  void guiDestroy() noexcept override;
  bool guiSetScale(double scale) noexcept override;
  bool guiSetSize(uint32_t width, uint32_t height) noexcept override;
  bool guiGetSize(uint32_t *width, uint32_t *height) noexcept override;
  bool guiShow() noexcept override;
  bool guiHide() noexcept override;
  bool guiSetParent(const clap_window *window) noexcept override;

  // Timer support extension
  bool implementsTimerSupport() const noexcept override { return true; }
  void onTimer(clap_id timerId) noexcept override;

  // Main thread callback (fallback when timer is not supported)
  void onMainThread() noexcept override;

  // Keyboard passthrough control
  // By default, all keypresses pass through to the DAW
  // Call setConsumeKeypresses(true) when the webview needs keyboard input
  // (e.g., text fields)
  void setConsumeKeypresses(bool consume) {
    consumeKeypresses.store(consume, std::memory_order_relaxed);
  }

  bool getConsumeKeypresses() const {
    return consumeKeypresses.load(std::memory_order_relaxed);
  }

  moodycamel::ReaderWriterQueue<lattice::ParameterChange> parameterChanges;
  moodycamel::ReaderWriterQueue<lattice::OutputNoteEvent> outputNoteEvents;
  moodycamel::ReaderWriterQueue<lattice::RawMidiEvent> rawMidiEvents;

#if LATTICE_HAS_ARA_CLAP
  bool hasAraSupport() const noexcept;
  const ARA::ARAFactory *getAraFactory() const noexcept;
  const ARA::ARAPlugInExtensionInstance *bindToAraDocumentController(
      ARA::ARADocumentControllerRef documentControllerRef,
      ARA::ARAPlugInInstanceRoleFlags knownRoles,
      ARA::ARAPlugInInstanceRoleFlags assignedRoles) const noexcept;
#endif

private:
  lattice::Processor &processor; // reference to processor
  std::unique_ptr<lattice::Processor> ownedProcessor; // set by owning constructor

  // Reused per-block port flattening. Reserved in prepareToPlay so the audio
  // thread does not allocate during normal operation.
  std::vector<float *> inputChannelPointers;
  std::vector<float *> outputChannelPointers;
  std::vector<float> silentInputScratch;
  std::vector<float> silentOutputScratch;

  void reserveChannelBuffers(uint32_t maxFrameCount);
  bool matchAudioPortsConfig(
      const clap_audio_port_configuration_request_t *requests,
      uint32_t requestCount, uint32_t *configIndex) const noexcept;

  clap_id timerId = CLAP_INVALID_ID;
  bool usingHostTimer = false; // Track if CLAP timer extension is active
  bool usingCallbackFallback =
      false; // Track if using request_callback fallback
  std::string htmlMntPoint = {};

  // Add GUI members
#ifdef LATTICE_LINUX
  void *webview = nullptr;
  std::string webviewProcessPath = "";
  pid_t webviewPid = 1;
  lattice::SharedMemoryQueue instanceMap;
  lattice::SharedMemoryQueue memoryQueue;

#else
  std::unique_ptr<choc::ui::WebView> webview;
#endif

  // Create a file path to the Linux webview process
  static std::string createTempFile(const char *path_template);

  // The editor size in logical (CSS) pixels. This is the size the web UI is
  // laid out at and the value the Csound side works with.
  uint32_t currentWidth = 800;  // Default width
  uint32_t currentHeight = 600; // Default height

  // The size of the editor window in physical pixels. This is what gets
  // reported to the host and what the native window is actually sized to.
  uint32_t physicalWidth = 800;
  uint32_t physicalHeight = 600;

  // True when the host has explicitly sized the view, in which case we report
  // back the size it asked for rather than recalculating it.
  bool sizeSetByHost = false;

  // Scale factor sent by the host via CLAP gui.set_scale (or VST3
  // IPlugViewContentScaleSupport::setContentScaleFactor).
  double hostScale = 1.0;

  // True once the host has sent us a scale factor.
  bool hostScaleProvided = false;

  // Scale factor reported by the operating system (DPI aware hosts only).
  // Zero means "not looked up yet".
  mutable double osScale = 0.0;

  // Utility functions for parameter handling
  void sendParameterValueToHost(clap_id paramId, double value) const noexcept;

  // Returns the scale factor currently in use for sizing the editor window.
  double getEffectiveScale() const;

  // Queries the OS for the current DPI scale factor (Windows only, returns
  // 1.0 everywhere else).
  double queryOSScale() const;

  // Converts a logical (CSS) size into a physical (pixel) size.
  uint32_t toPhysical(uint32_t logicalSize) const;

  // Converts a physical (pixel) size back into a logical (CSS) size.
  uint32_t toLogical(uint32_t physicalSize) const;

  // Applies the current logical size to the native window using the current
  // scale factor and tells the web UI to reflow.
  void applyScaledSize();

  // Resizes the native window to the given physical (pixel) size and tells
  // the web UI to reflow.
  bool resizeWindowTo(uint32_t width, uint32_t height) noexcept;

  void startTimer();
  void stopTimer();
  void processWebviewMessages();

  // Counts callbacks/producers that are currently touching the plugin's queues or webview, so
  // the destructor can wait for only those that are genuinely in flight instead of sleeping.
  class InFlightGuard
  {
  public:
    explicit InFlightGuard(std::atomic<std::uint32_t> &count) noexcept : count_(count)
    {
      count_.fetch_add(1, std::memory_order_acq_rel);
    }
    ~InFlightGuard() { count_.fetch_sub(1, std::memory_order_release); }
    InFlightGuard(const InFlightGuard &) = delete;
    InFlightGuard &operator=(const InFlightGuard &) = delete;

  private:
    std::atomic<std::uint32_t> &count_;
  };

  moodycamel::ReaderWriterQueue<std::string> webviewMessageQueue;
  std::atomic<bool> isShuttingDown{false};
  std::atomic<std::uint32_t> inFlight{0};

  // Keyboard handling
  // By default false - keys pass through to DAW via sendKeyEventToHost JS
  // binding Set to true when webview needs keyboard input (text fields, etc.)
  std::atomic<bool> consumeKeypresses{false};
#if LATTICE_WINDOWS
  HWND parentWindow = nullptr;
#endif
};

class LatticeProcessorPluginFactory {
public:
  static LatticeClapPlugin *createPlugin(const clap_host *host);
};
