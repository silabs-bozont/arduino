/*
 * This file is part of the Silicon Labs Arduino Core
 *
 * The MIT License (MIT)
 *
 * Copyright 2025 Silicon Laboratories Inc. www.silabs.com
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "Matter.h"
#include "MatterDeviceInstanceInfoProvider.h"
#include <silabs_stubs.h>
#include <util/endpoint-config-api.h>
#include <zap-generated/endpoint_config.h>
#include <platform/PlatformManager.h>
#include <QRCodeSetupPayloadParser.h>
#include <ManualSetupPayloadGenerator.h>
#include <ProvisionManager.h>
#include <platform/logging/LogV.h>
#include <cstdio>
#include <cstring>

using namespace chip;
using namespace chip::app;
using namespace ::chip::DeviceLayer;
using namespace ::chip::app::Clusters;
using namespace ::chip::DeviceLayer::Silabs;

// Must fit in gEmberAttributeIOBufferSpan (sized to ATTRIBUTE_LARGEST from ZAP),
// exceeding it makes emberAfSetDynamicEndpoint return CHIP_ERROR_NO_MEMORY
const uint16_t kDescriptorAttributeArraySize = ATTRIBUTE_LARGEST;

// Descriptor cluster attributes
DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(descriptorAttrs)
DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::DeviceTypeList::Id, ARRAY, kDescriptorAttributeArraySize, 0), /* DeviceTypeList */
DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::ServerList::Id, ARRAY, kDescriptorAttributeArraySize, 0),     /* ServerList */
DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::ClientList::Id, ARRAY, kDescriptorAttributeArraySize, 0),     /* ClientList */
DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::PartsList::Id, ARRAY, kDescriptorAttributeArraySize, 0),      /* PartsList */
DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::FeatureMap::Id, BITMAP32, 4, 0),                              /* FeatureMap */
DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();                                                                           /* ClusterRevision auto added by LIST_END */

// BridgedDeviceBasicInformation cluster attributes
DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(bridgedDeviceBasicAttrs)
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::NodeLabel::Id, CHAR_STRING, Device::DeviceDescStrSize, 0),    /* NodeLabel */
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::VendorName::Id, CHAR_STRING, Device::DeviceDescStrSize, 0),   /* VendorName */
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::ProductName::Id, CHAR_STRING, Device::DeviceDescStrSize, 0),  /* ProductName */
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::SerialNumber::Id, CHAR_STRING, Device::DeviceDescStrSize, 0), /* SerialNumber */
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::UniqueID::Id, CHAR_STRING, Device::DeviceDescStrSize, 0),     /* UniqueID */
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::Reachable::Id, BOOLEAN, 1, 0),                                /* Reachable */
DECLARE_DYNAMIC_ATTRIBUTE(BridgedDeviceBasicInformation::Attributes::FeatureMap::Id, BITMAP32, 4, 0),                              /* FeatureMap */
DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();                                                                                              /* ClusterRevision auto added by LIST_END */

// Identify cluster attributes
DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(identifyAttrs)
DECLARE_DYNAMIC_ATTRIBUTE(Identify::Attributes::IdentifyTime::Id, INT16U, 2, MATTER_ATTRIBUTE_FLAG_WRITABLE), /* IdentifyTime */
DECLARE_DYNAMIC_ATTRIBUTE(Identify::Attributes::IdentifyType::Id, INT8U, 1, 0),                               /* IdentifyType */
DECLARE_DYNAMIC_ATTRIBUTE(Identify::Attributes::FeatureMap::Id, BITMAP32, 4, 0),                              /* FeatureMap */
DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();                                                                         /* ClusterRevision auto added by LIST_END */

CommandId identifyIncomingCommands[] = {
  app::Clusters::Identify::Commands::Identify::Id,
  kInvalidCommandId,
};

// Groups cluster attributes
DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(groupsAttrs)
DECLARE_DYNAMIC_ATTRIBUTE(Groups::Attributes::NameSupport::Id, INT8U, 1, 0),   /* NameSupport */
DECLARE_DYNAMIC_ATTRIBUTE(Groups::Attributes::FeatureMap::Id, BITMAP32, 4, 0), /* FeatureMap */
DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();                                          /* ClusterRevision auto added by LIST_END */

CommandId groupsIncomingCommands[] = {
  app::Clusters::Groups::Commands::AddGroup::Id,
  app::Clusters::Groups::Commands::ViewGroup::Id,
  app::Clusters::Groups::Commands::GetGroupMembership::Id,
  app::Clusters::Groups::Commands::RemoveGroup::Id,
  app::Clusters::Groups::Commands::RemoveAllGroups::Id,
  app::Clusters::Groups::Commands::AddGroupIfIdentifying::Id,
  kInvalidCommandId,
};

CommandId groupsOutgoingCommands[] = {
  app::Clusters::Groups::Commands::AddGroupResponse::Id,
  app::Clusters::Groups::Commands::ViewGroupResponse::Id,
  app::Clusters::Groups::Commands::GetGroupMembershipResponse::Id,
  app::Clusters::Groups::Commands::RemoveGroupResponse::Id,
  kInvalidCommandId,
};

void IdentifyStartHandler(::Identify* identify)
{
  chip::EndpointId endpoint = identify->mCluster.Cluster().GetPaths()[0].mEndpointId;
  uint16_t endpointIndex = emberAfGetDynamicIndexFromEndpoint(endpoint);
  Device* dev = GetDeviceForEndpointIndex(endpointIndex);
  if (!dev) {
    return;
  }
  dev->HandleIdentifyStart();
}

void IdentifyStopHandler(::Identify* identify)
{
  chip::EndpointId endpoint = identify->mCluster.Cluster().GetPaths()[0].mEndpointId;
  uint16_t endpointIndex = emberAfGetDynamicIndexFromEndpoint(endpoint);
  Device* dev = GetDeviceForEndpointIndex(endpointIndex);
  if (!dev) {
    return;
  }
  dev->HandleIdentifyStop();
}

void TriggerIdentifyEffectHandler(::Identify* identify)
{
  ;
}

ArduinoMatterAppliance::ArduinoMatterAppliance() :
  base_matter_device(nullptr),
  identify_server(nullptr)
{
  ;
}

ArduinoMatterAppliance::~ArduinoMatterAppliance()
{
  this->deinit_identify();
}

bool ArduinoMatterAppliance::init_identify(chip::app::Clusters::Identify::IdentifyTypeEnum identify_type)
{
  if (this->identify_server != nullptr || this->base_matter_device == nullptr) {
    return false;
  }

  ::Identify* server = new (std::nothrow)::Identify(this->base_matter_device->GetEndpointId(),
                                                    IdentifyStartHandler,
                                                    IdentifyStopHandler,
                                                    identify_type,
                                                    TriggerIdentifyEffectHandler);
  if (server == nullptr) {
    return false;
  }

  this->identify_server = server;
  return true;
}

void ArduinoMatterAppliance::deinit_identify()
{
  delete this->identify_server;
  this->identify_server = nullptr;
}

bool ArduinoMatterAppliance::get_identify_in_progress()
{
  if (this->base_matter_device) {
    return this->base_matter_device->GetIdentifyInProgress();
  }
  return false;
}

void ArduinoMatterAppliance::set_device_name(const char* device_name)
{
  if (this->base_matter_device && device_name) {
    base_matter_device->SetName(device_name);
  }
}

void ArduinoMatterAppliance::set_vendor_name(const char* vendor_name)
{
  if (this->base_matter_device && vendor_name) {
    base_matter_device->SetVendorName(vendor_name);
  }
}

void ArduinoMatterAppliance::set_product_name(const char* product_name)
{
  if (this->base_matter_device && product_name) {
    base_matter_device->SetProductName(product_name);
  }
}

void ArduinoMatterAppliance::set_serial_number(const char* serial_number)
{
  if (this->base_matter_device && serial_number) {
    base_matter_device->SetSerialNumber(serial_number);
  }
}

bool ArduinoMatterAppliance::is_online()
{
  if (this->base_matter_device) {
    return base_matter_device->IsOnline();
  }
  return false;
}

void ArduinoMatterAppliance::set_device_change_callback(void (*matter_device_changed_cb)(void))
{
  if (this->base_matter_device) {
    this->base_matter_device->SetDeviceChangeCallback(matter_device_changed_cb);
  }
}

void MatterClass::begin()
{
  InitDynamicEndpointHandler();

  if (!arduino_matter_serial_number_user_set) {
    this->set_matter_device_property_string(
      arduino_matter_serial_number,
      kArduinoMatterDeviceNameCapacity,
      getDeviceUniqueIdStr().c_str());
  }
  InstallArduinoMatterDeviceInstanceInfoProvider();
}

void MatterClass::set_vendor_name(const char* vendor_name)
{
  this->set_matter_device_property_string(
    arduino_matter_vendor_name,
    kArduinoMatterDeviceNameCapacity,
    vendor_name);
}

void MatterClass::set_product_name(const char* product_name)
{
  this->set_matter_device_property_string(
    arduino_matter_product_name,
    kArduinoMatterDeviceNameCapacity,
    product_name);
}

void MatterClass::set_serial_number(const char* serial_number)
{
  if (!serial_number) {
    return;
  }
  this->set_matter_device_property_string(
    arduino_matter_serial_number,
    kArduinoMatterDeviceNameCapacity,
    serial_number);
  arduino_matter_serial_number_user_set = true;
}

void MatterClass::set_hardware_version(uint16_t hardware_version)
{
  arduino_matter_hardware_version = hardware_version;
}

void MatterClass::set_hardware_version_string(const char* hardware_version)
{
  this->set_matter_device_property_string(
    arduino_matter_hardware_version_string,
    kArduinoMatterHardwareVersionStringCapacity,
    hardware_version);
}

void MatterClass::set_software_version(uint32_t software_version)
{
  arduino_matter_software_version = software_version;
}

void MatterClass::set_software_version_string(const char* software_version)
{
  this->set_matter_device_property_string(
    arduino_matter_software_version_string,
    kArduinoMatterSoftwareVersionStringCapacity,
    software_version);
}

void MatterClass::disableBridgeEndpoint()
{
  constexpr EndpointId kBridgeEndpoint = 1;
  DeviceLayer::StackLock lock;
  if (!emberAfEndpointEnableDisable(kBridgeEndpoint, false)) {
    ChipLogError(DeviceLayer, "Failed to disable bridge endpoint %u", kBridgeEndpoint);
  }
}

String MatterClass::getManualPairingCode()
{
  std::string inputPayload = getOnboardingQRCodePayload().c_str();
  SetupPayload parsedSetupPayload;
  QRCodeSetupPayloadParser parser(inputPayload);
  CHIP_ERROR err = parser.populatePayload(parsedSetupPayload);
  if (err != CHIP_NO_ERROR) {
    return "N/A";
  }
  std::string manualPairingCode;
  err = ManualSetupPayloadGenerator(parsedSetupPayload).payloadDecimalStringRepresentation(manualPairingCode);
  if (err == CHIP_NO_ERROR) {
    return String(manualPairingCode.c_str());
  }
  return "N/A";
}

String MatterClass::getOnboardingQRCodeUrl()
{
  constexpr char kQrCodeBaseUrl[] = "https://project-chip.github.io/connectedhomeip/qrcode.html";
  constexpr char kUrlDataAssignmentPhrase[] = "?data=";

  char setupPayloadBuffer[chip::QRCodeBasicSetupPayloadGenerator::kMaxQRCodeBase38RepresentationLength + 1];
  chip::MutableCharSpan setupPayload(setupPayloadBuffer);
  CHIP_ERROR err = Provision::Manager::GetInstance().GetStorage().GetSetupPayload(setupPayload);
  if (CHIP_NO_ERROR == err) {
    chip::Platform::ScopedMemoryBuffer<char> qrCodeBuffer;
    const size_t qrCodeBufferMaxSize = strlen(kQrCodeBaseUrl) + strlen(kUrlDataAssignmentPhrase) + 3 * setupPayload.size() + 1;
    qrCodeBuffer.Alloc(qrCodeBufferMaxSize);

    if (GetQRCodeUrl(qrCodeBuffer.Get(), qrCodeBufferMaxSize, setupPayload) == CHIP_NO_ERROR) {
      return qrCodeBuffer.Get();
    }
  }
  return "N/A";
}

String MatterClass::getOnboardingQRCodePayload()
{
  char setupPayloadBuffer[chip::QRCodeBasicSetupPayloadGenerator::kMaxQRCodeBase38RepresentationLength + 1];
  chip::MutableCharSpan setupPayload(setupPayloadBuffer);
  CHIP_ERROR err = Provision::Manager::GetInstance().GetStorage().GetSetupPayload(setupPayload);
  if (CHIP_NO_ERROR == err) {
    return setupPayload.data();
  }
  return "N/A";
}

bool MatterClass::isDeviceCommissioned()
{
  return ConnectivityMgr().IsThreadProvisioned();
}

bool MatterClass::isDeviceThreadConnected()
{
  return ConnectivityMgr().IsThreadAttached();
}

void MatterClass::decommission()
{
  LogErrorOnFailure(PlatformMgr().ScheduleWork([](intptr_t) {
    PlatformMgr().HandleServerShuttingDown(); // HandleServerShuttingDown calls OnShutdown() which is only implemented for the
                                              // basic information cluster it seems. And triggers and Event flush, which is not
                                              // relevant when there are no fabrics left
    ConfigurationMgr().InitiateFactoryReset();
  }));

  while (1) {
    // Wait for the factory reset to complete
    // The device will reboot after the decommissioning has completed
    yield();
  }
}

// Formats one Matter SDK log line and sends it to the debug log output.
// The line goes out in a single write, so prints from other tasks cannot split it.
// Not inlined to keep the line buffer off the stack while the SDK formats its own copy.
__attribute__((noinline)) void MatterClass::debug_log_write(const char* module, uint8_t category, const char* msg, va_list args)
{
  Print* output = this->debug_log_output.load();
  // The output is written with blocking calls which are not allowed in interrupt context
  if (output == nullptr || xPortIsInsideInterrupt()) {
    return;
  }

  char category_char;
  switch (category) {
    case chip::Logging::kLogCategory_Error:
      category_char = 'E';
      break;
    case chip::Logging::kLogCategory_Detail:
      category_char = 'D';
      break;
    default:
      category_char = 'I';
      break;
  }

  char line[CHIP_CONFIG_LOG_MESSAGE_MAX_SIZE];
  // Leave room for the line ending, longer messages are truncated
  const size_t capacity = sizeof(line) - 2;
  const unsigned long now_ms = millis();

  int written = snprintf(line, capacity, "[%lu.%03lu][%c][%s] ", now_ms / 1000, now_ms % 1000, category_char, module);
  if (written < 0) {
    return;
  }
  size_t len = min(static_cast<size_t>(written), capacity - 1);

  written = vsnprintf(line + len, capacity - len, msg, args);
  if (written > 0) {
    len = min(len + static_cast<size_t>(written), capacity - 1);
  }
  line[len++] = '\r';
  line[len++] = '\n';

  output->write(reinterpret_cast<const uint8_t*>(line), len);
}

// Receives every Matter SDK log message while debug logging is enabled.
// Static because the SDK takes a plain function pointer, it forwards to the Matter instance.
void MatterClass::debug_log_redirect(const char* module, uint8_t category, const char* msg, va_list args)
{
  // Keep the default log output of the SDK (RTT) working
  va_list platform_args;
  va_copy(platform_args, args);
  chip::Logging::Platform::LogV(module, category, msg, platform_args);
  va_end(platform_args);

  Matter.debug_log_write(module, category, msg, args);
}

void MatterClass::enableDebugLogging(Print& output)
{
  this->debug_log_output.store(&output);
  chip::Logging::SetLogRedirectCallback(MatterClass::debug_log_redirect);
}

void MatterClass::disableDebugLogging()
{
  chip::Logging::SetLogRedirectCallback(nullptr);
  this->debug_log_output.store(nullptr);
}

void MatterClass::set_matter_device_property_string(char* dest, size_t capacity, const char* src)
{
  if (!dest || !src || capacity == 0) {
    return;
  }
  std::strncpy(dest, src, capacity - 1);
  dest[capacity - 1] = '\0';
}

MatterClass Matter;

void CallMatterReportingCallback(intptr_t closure)
{
  auto path = reinterpret_cast<app::ConcreteAttributePath*>(closure);
  MatterReportingAttributeChangeCallback(*path);
  Platform::Delete(path);
}

void ScheduleMatterReportingCallback(EndpointId endpointId, ClusterId cluster, AttributeId attribute)
{
  auto* path = Platform::New<app::ConcreteAttributePath>(endpointId, cluster, attribute);
  LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(CallMatterReportingCallback, reinterpret_cast<intptr_t>(path)));
}
