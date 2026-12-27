/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MBIM 1.0 wire format (USB-IF Mobile Broadband Interface Model 1.0).
 *
 * Integers are little-endian. UUIDs are carried in network byte order, in the
 * order they are written. Strings are UTF-16LE without a terminator. An
 * OL pair is {Offset, Size} in bytes; offsets count from the start of the
 * structure that holds the pair, and every variable field starts on a 4-byte
 * boundary. A zero Size has a zero Offset.
 */
#ifndef MTK_WWAN_MBIM_PROTOCOL_H
#define MTK_WWAN_MBIM_PROTOCOL_H

/* Message types. */
#define MBIM_OPEN_MSG 0x00000001U
#define MBIM_CLOSE_MSG 0x00000002U
#define MBIM_COMMAND_MSG 0x00000003U
#define MBIM_HOST_ERROR_MSG 0x00000004U
#define MBIM_OPEN_DONE 0x80000001U
#define MBIM_CLOSE_DONE 0x80000002U
#define MBIM_COMMAND_DONE 0x80000003U
#define MBIM_FUNCTION_ERROR_MSG 0x80000004U
#define MBIM_INDICATE_STATUS_MSG 0x80000007U

/*
 * Layouts (byte offsets).
 *   MBIM_MESSAGE_HEADER   0 MessageType, 4 MessageLength, 8 TransactionId
 *   MBIM_FRAGMENT_HEADER 12 TotalFragments, 16 CurrentFragment
 *   OPEN_MSG             12 MaxControlTransfer                     (16)
 *   OPEN_DONE/CLOSE_DONE 12 Status                                 (16)
 *   CLOSE_MSG                                                      (12)
 *   HOST_ERROR/FUNCTION_ERROR 12 ErrorStatusCode                   (16)
 *   COMMAND_MSG   20 DeviceServiceId[16], 36 Cid, 40 CommandType,
 *                 44 InformationBufferLength, 48 InformationBuffer
 *   COMMAND_DONE  20 DeviceServiceId[16], 36 Cid, 40 Status,
 *                 44 InformationBufferLength, 48 InformationBuffer
 *   INDICATE_STATUS 20 DeviceServiceId[16], 36 Cid,
 *                 40 InformationBufferLength, 44 InformationBuffer
 * Fragments after the first repeat the message and fragment headers and
 * continue the bytes that follow offset 20.
 */
#define MBIM_MESSAGE_HEADER_SIZE 12U
#define MBIM_FRAGMENTED_HEADER_SIZE 20U
#define MBIM_OPEN_MSG_SIZE 16U
#define MBIM_CLOSE_MSG_SIZE 12U
#define MBIM_STATUS_MSG_SIZE 16U
#define MBIM_COMMAND_MSG_HEADER_SIZE 48U
#define MBIM_COMMAND_DONE_HEADER_SIZE 48U
#define MBIM_INDICATE_STATUS_HEADER_SIZE 44U
#define MBIM_COMMAND_PAYLOAD_HEADER_SIZE 28U /* after the fragment header */

#define MBIM_COMMAND_TYPE_QUERY 0U
#define MBIM_COMMAND_TYPE_SET 1U

/* MBIM_PROTOCOL_ERROR. */
#define MBIM_ERROR_TIMEOUT_FRAGMENT 1U
#define MBIM_ERROR_FRAGMENT_OUT_OF_SEQUENCE 2U
#define MBIM_ERROR_LENGTH_MISMATCH 3U
#define MBIM_ERROR_DUPLICATED_TID 4U
#define MBIM_ERROR_NOT_OPENED 5U
#define MBIM_ERROR_UNKNOWN 6U
#define MBIM_ERROR_CANCEL 7U
#define MBIM_ERROR_MAX_TRANSFER 8U

/* MBIM_STATUS_CODES. */
#define MBIM_STATUS_SUCCESS 0U
#define MBIM_STATUS_BUSY 1U
#define MBIM_STATUS_FAILURE 2U
#define MBIM_STATUS_SIM_NOT_INSERTED 3U
#define MBIM_STATUS_BAD_SIM 4U
#define MBIM_STATUS_PIN_REQUIRED 5U
#define MBIM_STATUS_PIN_DISABLED 6U
#define MBIM_STATUS_NOT_REGISTERED 7U
#define MBIM_STATUS_PROVIDERS_NOT_FOUND 8U
#define MBIM_STATUS_NO_DEVICE_SUPPORT 9U
#define MBIM_STATUS_PROVIDER_NOT_VISIBLE 10U
#define MBIM_STATUS_DATA_CLASS_NOT_AVAILABLE 11U
#define MBIM_STATUS_PACKET_SERVICE_DETACHED 12U
#define MBIM_STATUS_MAX_ACTIVATED_CONTEXTS 13U
#define MBIM_STATUS_NOT_INITIALIZED 14U
#define MBIM_STATUS_VOICE_CALL_IN_PROGRESS 15U
#define MBIM_STATUS_CONTEXT_NOT_ACTIVATED 16U
#define MBIM_STATUS_SERVICE_NOT_ACTIVATED 17U
#define MBIM_STATUS_INVALID_ACCESS_STRING 18U
#define MBIM_STATUS_INVALID_USER_NAME_PWD 19U
#define MBIM_STATUS_RADIO_POWER_OFF 20U
#define MBIM_STATUS_INVALID_PARAMETERS 21U
#define MBIM_STATUS_READ_FAILURE 22U
#define MBIM_STATUS_WRITE_FAILURE 23U
#define MBIM_STATUS_NO_PHONEBOOK 25U
#define MBIM_STATUS_PARAMETER_TOO_LONG 26U
#define MBIM_STATUS_STK_BUSY 27U
#define MBIM_STATUS_OPERATION_NOT_ALLOWED 28U
#define MBIM_STATUS_MEMORY_FAILURE 29U
#define MBIM_STATUS_INVALID_MEMORY_INDEX 30U
#define MBIM_STATUS_MEMORY_FULL 31U
#define MBIM_STATUS_FILTER_NOT_SUPPORTED 32U
#define MBIM_STATUS_DSS_INSTANCE_LIMIT 33U
#define MBIM_STATUS_INVALID_DEVICE_SERVICE_OPERATION 34U
#define MBIM_STATUS_AUTH_INCORRECT_AUTN 35U
#define MBIM_STATUS_AUTH_SYNC_FAILURE 36U
#define MBIM_STATUS_AUTH_AMF_NOT_SET 37U
#define MBIM_STATUS_CONTEXT_NOT_SUPPORTED 38U
#define MBIM_STATUS_SMS_UNKNOWN_SMSC_ADDRESS 100U
#define MBIM_STATUS_SMS_NETWORK_TIMEOUT 101U
#define MBIM_STATUS_SMS_LANG_NOT_SUPPORTED 102U
#define MBIM_STATUS_SMS_ENCODING_NOT_SUPPORTED 103U
#define MBIM_STATUS_SMS_FORMAT_NOT_SUPPORTED 104U

/* Device service UUIDs (initializer bytes). */
#define MBIM_UUID_BASIC_CONNECT_BYTES                                         \
  {0xa2, 0x89, 0xcc, 0x33, 0xbc, 0xbb, 0x8b, 0x4f,                            \
   0xb6, 0xb0, 0x13, 0x3e, 0xc2, 0xaa, 0xe6, 0xdf}
#define MBIM_UUID_SMS_BYTES                                                   \
  {0x53, 0x3f, 0xbe, 0xeb, 0x14, 0xfe, 0x44, 0x67,                            \
   0x9f, 0x90, 0x33, 0xa2, 0x23, 0xe5, 0x6c, 0x3f}
#define MBIM_UUID_BASIC_CONNECT_EXTENSIONS_BYTES                              \
  {0x3d, 0x01, 0xdc, 0xc5, 0xfe, 0xf5, 0x4d, 0x05,                            \
   0x0d, 0x3a, 0xbe, 0xf7, 0x05, 0x8e, 0x9a, 0xaf}
#define MBIM_UUID_USSD_BYTES                                                  \
  {0xe5, 0x50, 0xa0, 0xc8, 0x5e, 0x82, 0x47, 0x9e,                            \
   0x82, 0xf7, 0x10, 0xab, 0xf4, 0xc3, 0x35, 0x1f}
#define MBIM_CONTEXT_TYPE_NONE_BYTES                                          \
  {0xb4, 0x3f, 0x75, 0x8c, 0xa5, 0x60, 0x4b, 0x46,                            \
   0xb3, 0x5e, 0xc5, 0x86, 0x96, 0x41, 0xfb, 0x54}
#define MBIM_CONTEXT_TYPE_INTERNET_BYTES                                      \
  {0x7e, 0x5e, 0x2a, 0x7e, 0x4e, 0x6f, 0x72, 0x72,                            \
   0x73, 0x6b, 0x65, 0x6e, 0x7e, 0x5e, 0x2a, 0x7e}
#define MBIM_CONTEXT_TYPE_MMS_BYTES                                           \
  {0x46, 0x72, 0x66, 0x64, 0x72, 0x69, 0x6b, 0xc6,                            \
   0x96, 0x24, 0xd1, 0xd3, 0x53, 0x89, 0xac, 0xa9}
#define MBIM_CONTEXT_TYPE_IMS_BYTES                                           \
  {0x21, 0x61, 0x0d, 0x01, 0x30, 0x74, 0x4b, 0xce,                            \
   0x94, 0x25, 0xb5, 0x3a, 0x07, 0xd6, 0x97, 0xd6}

/* BASIC_CONNECT CIDs. */
#define MBIM_CID_DEVICE_CAPS 1U
#define MBIM_CID_SUBSCRIBER_READY_STATUS 2U
#define MBIM_CID_RADIO_STATE 3U
#define MBIM_CID_PIN 4U
#define MBIM_CID_PIN_LIST 5U
#define MBIM_CID_HOME_PROVIDER 6U
#define MBIM_CID_PREFERRED_PROVIDERS 7U
#define MBIM_CID_VISIBLE_PROVIDERS 8U
#define MBIM_CID_REGISTER_STATE 9U
#define MBIM_CID_PACKET_SERVICE 10U
#define MBIM_CID_SIGNAL_STATE 11U
#define MBIM_CID_CONNECT 12U
#define MBIM_CID_PROVISIONED_CONTEXTS 13U
#define MBIM_CID_SERVICE_ACTIVATION 14U
#define MBIM_CID_IP_CONFIGURATION 15U
#define MBIM_CID_DEVICE_SERVICES 16U
#define MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST 19U
#define MBIM_CID_PACKET_STATISTICS 20U
#define MBIM_CID_NETWORK_IDLE_HINT 21U
#define MBIM_CID_EMERGENCY_MODE 22U
#define MBIM_CID_IP_PACKET_FILTERS 23U
#define MBIM_CID_MULTICARRIER_PROVIDERS 24U

/* SMS CIDs. */
#define MBIM_CID_SMS_CONFIGURATION 1U
#define MBIM_CID_SMS_READ 2U
#define MBIM_CID_SMS_SEND 3U
#define MBIM_CID_SMS_DELETE 4U
#define MBIM_CID_SMS_MESSAGE_STORE_STATUS 5U

/* BASIC_CONNECT_EXTENSIONS CIDs. */
#define MBIM_CID_LTE_ATTACH_CONFIG 3U
#define MBIM_CID_LTE_ATTACH_STATUS 4U
#define MBIM_CID_MS_SYS_CAPS 5U
#define MBIM_CID_MS_DEVICE_CAPS_V2 6U
#define MBIM_CID_MS_DEVICE_SLOT_MAPPINGS 7U
#define MBIM_CID_MS_SLOT_INFO_STATUS 8U

/*
 * MBIM_DEVICE_CAPS_INFO (64 + data): 0 DeviceType, 4 CellularClass,
 * 8 VoiceClass, 12 SimClass, 16 DataClass, 20 SmsCaps, 24 ControlCaps,
 * 28 MaxSessions, 32 CustomDataClass OL, 40 DeviceId OL, 48 FirmwareInfo OL,
 * 56 HardwareInfo OL.
 */
#define MBIM_DEVICE_TYPE_EMBEDDED 1U
#define MBIM_CELLULAR_CLASS_GSM 1U
#define MBIM_VOICE_CLASS_NO_VOICE 1U
#define MBIM_SIM_CLASS_REMOVABLE 2U
#define MBIM_DATA_CLASS_NONE 0x00U
#define MBIM_DATA_CLASS_GPRS 0x01U
#define MBIM_DATA_CLASS_EDGE 0x02U
#define MBIM_DATA_CLASS_UMTS 0x04U
#define MBIM_DATA_CLASS_HSDPA 0x08U
#define MBIM_DATA_CLASS_HSUPA 0x10U
#define MBIM_DATA_CLASS_LTE 0x20U
#define MBIM_SMS_CAPS_PDU_RECEIVE 0x01U
#define MBIM_SMS_CAPS_PDU_SEND 0x02U
#define MBIM_CTRL_CAPS_REG_MANUAL 0x01U
#define MBIM_DEVICE_ID_MAX_CHARS 36U
#define MBIM_FIRMWARE_INFO_MAX_CHARS 30U
#define MBIM_HARDWARE_INFO_MAX_CHARS 30U

/*
 * MBIM_SUBSCRIBER_READY_INFO (28 + 8n + data): 0 ReadyState,
 * 4 SubscriberId OL, 12 SimIccId OL, 20 ReadyInfo, 24 ElementCount,
 * 28 TelephoneNumbers OL[ElementCount].
 */
#define MBIM_SUBSCRIBER_READY_NOT_INITIALIZED 0U
#define MBIM_SUBSCRIBER_READY_INITIALIZED 1U
#define MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED 2U
#define MBIM_SUBSCRIBER_READY_BAD_SIM 3U
#define MBIM_SUBSCRIBER_READY_FAILURE 4U
#define MBIM_SUBSCRIBER_READY_NOT_ACTIVATED 5U
#define MBIM_SUBSCRIBER_READY_DEVICE_LOCKED 6U
#define MBIM_SUBSCRIBER_ID_MAX_CHARS 15U
#define MBIM_SIM_ICCID_MAX_CHARS 20U
#define MBIM_TELEPHONE_NUMBER_MAX_CHARS 22U

/* MBIM_SET_RADIO_STATE: 0 RadioState. MBIM_RADIO_STATE_INFO: 0 HwRadioState,
   4 SwRadioState. */
#define MBIM_RADIO_OFF 0U
#define MBIM_RADIO_ON 1U

/*
 * MBIM_SET_PIN (24 + data): 0 PinType, 4 PinOperation, 8 Pin OL,
 * 16 NewPin OL. MBIM_PIN_INFO: 0 PinType, 4 PinState, 8 RemainingAttempts.
 * MBIM_PIN_LIST_INFO: ten MBIM_PIN_DESC {PinMode, PinFormat, PinLengthMin,
 * PinLengthMax}: Pin1, Pin2, DeviceSimPin, DeviceFirstSimPin, NetworkPin,
 * NetworkSubsetPin, ServiceProviderPin, CorporatePin, SubsidyLock, Custom.
 */
#define MBIM_PIN_TYPE_NONE 0U
#define MBIM_PIN_TYPE_CUSTOM 1U
#define MBIM_PIN_TYPE_PIN1 2U
#define MBIM_PIN_TYPE_PIN2 3U
#define MBIM_PIN_TYPE_DEVICE_SIM_PIN 4U
#define MBIM_PIN_TYPE_DEVICE_FIRST_SIM_PIN 5U
#define MBIM_PIN_TYPE_NETWORK_PIN 6U
#define MBIM_PIN_TYPE_NETWORK_SUBSET_PIN 7U
#define MBIM_PIN_TYPE_SERVICE_PROVIDER_PIN 8U
#define MBIM_PIN_TYPE_CORPORATE_PIN 9U
#define MBIM_PIN_TYPE_SUBSIDY_LOCK 10U
#define MBIM_PIN_TYPE_PUK1 11U
#define MBIM_PIN_TYPE_PUK2 12U
#define MBIM_PIN_TYPE_DEVICE_FIRST_SIM_PUK 13U
#define MBIM_PIN_TYPE_NETWORK_PUK 14U
#define MBIM_PIN_TYPE_NETWORK_SUBSET_PUK 15U
#define MBIM_PIN_TYPE_SERVICE_PROVIDER_PUK 16U
#define MBIM_PIN_TYPE_CORPORATE_PUK 17U
#define MBIM_PIN_STATE_UNLOCKED 0U
#define MBIM_PIN_STATE_LOCKED 1U
#define MBIM_PIN_OPERATION_ENTER 0U
#define MBIM_PIN_OPERATION_ENABLE 1U
#define MBIM_PIN_OPERATION_DISABLE 2U
#define MBIM_PIN_OPERATION_CHANGE 3U
#define MBIM_PIN_MODE_NOT_SUPPORTED 0U
#define MBIM_PIN_MODE_ENABLED 1U
#define MBIM_PIN_MODE_DISABLED 2U
#define MBIM_PIN_FORMAT_UNKNOWN 0U
#define MBIM_PIN_FORMAT_NUMERIC 1U
#define MBIM_PIN_ATTEMPTS_UNKNOWN 0xFFFFFFFFU
#define MBIM_PIN_LIST_INFO_SIZE 160U

/*
 * MBIM_PROVIDER (32 + data): 0 ProviderId OL, 8 ProviderState,
 * 12 ProviderName OL, 20 CellularClass, 24 Rssi, 28 ErrorRate.
 * MBIM_PROVIDERS: 0 ElementCount, 4 ProvidersRefList OL[ElementCount].
 * MBIM_VISIBLE_PROVIDERS_REQ: 0 Action (optional).
 */
#define MBIM_PROVIDER_FIXED_SIZE 32U
#define MBIM_PROVIDER_STATE_HOME 0x01U
#define MBIM_PROVIDER_STATE_FORBIDDEN 0x02U
#define MBIM_PROVIDER_STATE_PREFERRED 0x04U
#define MBIM_PROVIDER_STATE_VISIBLE 0x08U
#define MBIM_PROVIDER_STATE_REGISTERED 0x10U
#define MBIM_PROVIDER_ID_MAX_CHARS 6U
#define MBIM_PROVIDER_NAME_MAX_CHARS 20U
#define MBIM_RSSI_UNKNOWN 99U
#define MBIM_ERROR_RATE_UNKNOWN 99U

/*
 * MBIM_SET_REGISTRATION_STATE (16 + data): 0 ProviderId OL,
 * 8 RegisterAction, 12 DataClass.
 * MBIM_REGISTRATION_STATE_INFO (48 + data): 0 NwError, 4 RegisterState,
 * 8 RegisterMode, 12 AvailableDataClasses, 16 CurrentCellularClass,
 * 20 ProviderId OL, 28 ProviderName OL, 36 RoamingText OL,
 * 44 RegistrationFlag.
 */
#define MBIM_REGISTER_STATE_UNKNOWN 0U
#define MBIM_REGISTER_STATE_DEREGISTERED 1U
#define MBIM_REGISTER_STATE_SEARCHING 2U
#define MBIM_REGISTER_STATE_HOME 3U
#define MBIM_REGISTER_STATE_ROAMING 4U
#define MBIM_REGISTER_STATE_PARTNER 5U
#define MBIM_REGISTER_STATE_DENIED 6U
#define MBIM_REGISTER_MODE_UNKNOWN 0U
#define MBIM_REGISTER_MODE_AUTOMATIC 1U
#define MBIM_REGISTER_MODE_MANUAL 2U
#define MBIM_REGISTER_ACTION_AUTOMATIC 0U
#define MBIM_REGISTER_ACTION_MANUAL 1U
#define MBIM_REGISTRATION_FLAG_PACKET_SERVICE_AUTOMATIC_ATTACH 0x2U
#define MBIM_REGISTRATION_STATE_INFO_FIXED_SIZE 48U

/*
 * MBIM_SET_PACKET_SERVICE: 0 PacketServiceAction.
 * MBIM_PACKET_SERVICE_INFO (28): 0 NwError, 4 PacketServiceState,
 * 8 HighestAvailableDataClass, 12 UplinkSpeed (u64), 20 DownlinkSpeed (u64).
 */
#define MBIM_PACKET_SERVICE_ACTION_ATTACH 0U
#define MBIM_PACKET_SERVICE_ACTION_DETACH 1U
#define MBIM_PACKET_SERVICE_STATE_UNKNOWN 0U
#define MBIM_PACKET_SERVICE_STATE_ATTACHED 2U
#define MBIM_PACKET_SERVICE_STATE_DETACHED 4U

/*
 * MBIM_SET_SIGNAL_STATE (12): 0 SignalStrengthInterval, 4 RssiThreshold,
 * 8 ErrorRateThreshold. MBIM_SIGNAL_STATE_INFO (20): 0 Rssi, 4 ErrorRate,
 * 8 SignalStrengthInterval, 12 RssiThreshold, 16 ErrorRateThreshold.
 */
#define MBIM_SIGNAL_THRESHOLD_DISABLED 0xFFFFFFFFU

/*
 * MBIM_SET_CONNECT (60 + data): 0 SessionId, 4 ActivationCommand,
 * 8 AccessString OL, 16 UserName OL, 24 Password OL, 32 Compression,
 * 36 AuthProtocol, 40 IPType, 44 ContextType[16].
 * MBIM_CONNECT_INFO (36): 0 SessionId, 4 ActivationState, 8 VoiceCallState,
 * 12 IPType, 16 ContextType[16], 32 NwError.
 */
#define MBIM_SET_CONNECT_FIXED_SIZE 60U
#define MBIM_CONNECT_INFO_SIZE 36U
#define MBIM_ACTIVATION_COMMAND_DEACTIVATE 0U
#define MBIM_ACTIVATION_COMMAND_ACTIVATE 1U
#define MBIM_ACTIVATION_STATE_UNKNOWN 0U
#define MBIM_ACTIVATION_STATE_ACTIVATED 1U
#define MBIM_ACTIVATION_STATE_ACTIVATING 2U
#define MBIM_ACTIVATION_STATE_DEACTIVATED 3U
#define MBIM_ACTIVATION_STATE_DEACTIVATING 4U
#define MBIM_VOICE_CALL_STATE_NONE 0U
#define MBIM_AUTH_PROTOCOL_NONE 0U
#define MBIM_AUTH_PROTOCOL_PAP 1U
#define MBIM_AUTH_PROTOCOL_CHAP 2U
#define MBIM_AUTH_PROTOCOL_MSCHAPV2 3U
#define MBIM_CONTEXT_IP_TYPE_DEFAULT 0U
#define MBIM_CONTEXT_IP_TYPE_IPV4 1U
#define MBIM_CONTEXT_IP_TYPE_IPV6 2U
#define MBIM_CONTEXT_IP_TYPE_IPV4V6 3U
#define MBIM_CONTEXT_IP_TYPE_IPV4_AND_IPV6 4U
#define MBIM_ACCESS_STRING_MAX_CHARS 100U
#define MBIM_USER_NAME_MAX_CHARS 255U
#define MBIM_PASSWORD_MAX_CHARS 255U

/*
 * MBIM_SET_PROVISIONED_CONTEXT (60 + data): 0 ContextId, 4 ContextType[16],
 * 20 AccessString OL, 28 UserName OL, 36 Password OL, 44 Compression,
 * 48 AuthProtocol, 52 ProviderId OL.
 * MBIM_CONTEXT (52 + data): 0 ContextId, 4 ContextType[16],
 * 20 AccessString OL, 28 UserName OL, 36 Password OL, 44 Compression,
 * 48 AuthProtocol. MBIM_PROVISIONED_CONTEXTS_INFO: 0 ElementCount,
 * 4 ContextRefList OL[ElementCount].
 */
#define MBIM_SET_PROVISIONED_CONTEXT_FIXED_SIZE 60U
#define MBIM_CONTEXT_FIXED_SIZE 52U
#define MBIM_CONTEXT_ID_APPEND 0xFFFFFFFFU

/*
 * "MB LTE Attach Operations" in the WDK.
 * MBIM_MS_SET_LTE_ATTACH_CONFIG: 0 Operation, 4 ElementCount (3),
 *   8 MsLteAttachContextRefList OL[3].
 * MBIM_MS_LTE_ATTACH_CONFIG_INFO: 0 ElementCount (3),
 *   4 MsLteAttachContextRefList OL[3].
 * MBIM_MS_LTE_ATTACH_CONTEXT (44 + data): 0 IPType, 4 Roaming, 8 Source,
 *   12 AccessString OL, 20 UserName OL, 28 Password OL, 36 Compression,
 *   40 AuthProtocol.
 * MBIM_MS_LTE_ATTACH_STATUS (40 + data): 0 LteAttachState, 4 IPType,
 *   8 AccessString OL, 16 UserName OL, 24 Password OL, 32 Compression,
 *   36 AuthProtocol.
 */
#define MBIM_LTE_ATTACH_CONTEXT_FIXED_SIZE 44U
#define MBIM_LTE_ATTACH_OPERATION_DEFAULT 0U
#define MBIM_LTE_ATTACH_OPERATION_RESTORE_FACTORY 1U
#define MBIM_LTE_ATTACH_ROAMING_HOME 0U
#define MBIM_LTE_ATTACH_ROAMING_PARTNER 1U
#define MBIM_LTE_ATTACH_ROAMING_NON_PARTNER 2U
#define MBIM_LTE_ATTACH_STATE_DETACHED 0U
#define MBIM_LTE_ATTACH_STATE_ATTACHED 1U
#define MBIM_CONTEXT_SOURCE_MODEM 3U
#define MBIM_COMPRESSION_NONE 0U
#define MBIM_COMPRESSION_ENABLE 1U

/*
 * MBIM_IP_CONFIGURATION_INFO (60 + data): 0 SessionId,
 * 4 IPv4ConfigurationAvailable, 8 IPv6ConfigurationAvailable,
 * 12 IPv4AddressCount, 16 IPv4AddressOffset, 20 IPv6AddressCount,
 * 24 IPv6AddressOffset, 28 IPv4GatewayOffset, 32 IPv6GatewayOffset,
 * 36 IPv4DnsServerCount, 40 IPv4DnsServerOffset, 44 IPv6DnsServerCount,
 * 48 IPv6DnsServerOffset, 52 IPv4Mtu, 56 IPv6Mtu.
 * MBIM_IPV4_ELEMENT {OnLinkPrefixLength, Address[4]} (8),
 * MBIM_IPV6_ELEMENT {OnLinkPrefixLength, Address[16]} (20).
 */
#define MBIM_IP_CONFIGURATION_INFO_FIXED_SIZE 60U
#define MBIM_IP_CONFIGURATION_AVAILABLE_ADDRESS 0x1U
#define MBIM_IP_CONFIGURATION_AVAILABLE_GATEWAY 0x2U
#define MBIM_IP_CONFIGURATION_AVAILABLE_DNS 0x4U
#define MBIM_IP_CONFIGURATION_AVAILABLE_MTU 0x8U

/*
 * MBIM_DEVICE_SERVICES_INFO: 0 DeviceServicesCount, 4 MaxDssSessions,
 * 8 DeviceServicesRefList OL[count]. MBIM_DEVICE_SERVICE_ELEMENT:
 * 0 DeviceServiceId[16], 16 DssPayload, 20 MaxDssInstances, 24 CidCount,
 * 28 CidList[CidCount].
 * MBIM_DEVICE_SERVICE_SUBSCRIBE_LIST: 0 ElementCount,
 * 4 DeviceServiceSubscribeRefList OL[count]. MBIM_EVENT_ENTRY:
 * 0 DeviceServiceId[16], 16 CidCount, 20 CidList[CidCount].
 */

/*
 * MBIM_PACKET_STATISTICS_INFO (48): 0 InDiscards, 4 InErrors,
 * 8 InOctets (u64), 16 InPackets (u64), 24 OutOctets (u64),
 * 32 OutPackets (u64), 40 OutErrors, 44 OutDiscards.
 * MBIM_NETWORK_IDLE_HINT (4): 0 NetworkIdleHintState.
 * MBIM_EMERGENCY_MODE_INFO (4): 0 EmergencyMode.
 */
#define MBIM_PACKET_STATISTICS_INFO_SIZE 48U
#define MBIM_EMERGENCY_MODE_OFF 0U
#define MBIM_NETWORK_IDLE_HINT_DISABLED 0U
#define MBIM_NETWORK_IDLE_HINT_ENABLED 1U

/*
 * SMS.
 * MBIM_SET_SMS_CONFIGURATION (12 + data): 0 Format, 4 ScAddress OL.
 * MBIM_SMS_CONFIGURATION_INFO (24 + data): 0 SmsStorageState, 4 Format,
 *   8 MaxMessages, 12 CdmaShortMessageSize, 16 ScAddress OL.
 * MBIM_SMS_READ_REQ (12): 0 Format, 4 Flag, 8 MessageIndex.
 * MBIM_SMS_READ_INFO: 0 Format, 4 ElementCount, 8 SmsRefList OL[count].
 * MBIM_SMS_PDU_RECORD (16 + data): 0 MessageIndex, 4 MessageStatus,
 *   8 PduData OL. PduData starts with the SMSC address (3GPP TS 27.005).
 * MBIM_SET_SMS_SEND (12 + data): 0 Format, 4 Message OL -> MBIM_SMS_SEND_PDU
 *   {0 PduData OL}.
 * MBIM_SMS_SEND_INFO (4): 0 MessageReference.
 * MBIM_SET_SMS_DELETE (8): 0 Flag, 4 MessageIndex.
 * MBIM_SMS_STATUS_INFO (8): 0 Flag, 4 MessageIndex.
 */
#define MBIM_SMS_STORAGE_NOT_INITIALIZED 0U
#define MBIM_SMS_STORAGE_INITIALIZED 1U
#define MBIM_SMS_FORMAT_PDU 0U
#define MBIM_SMS_FORMAT_CDMA 1U
#define MBIM_SMS_FLAG_ALL 0U
#define MBIM_SMS_FLAG_INDEX 1U
#define MBIM_SMS_FLAG_NEW 2U
#define MBIM_SMS_FLAG_OLD 3U
#define MBIM_SMS_FLAG_SENT 4U
#define MBIM_SMS_FLAG_DRAFT 5U
#define MBIM_SMS_STATUS_NEW 0U
#define MBIM_SMS_STATUS_OLD 1U
#define MBIM_SMS_STATUS_DRAFT 2U
#define MBIM_SMS_STATUS_SENT 3U
#define MBIM_SMS_STATUS_FLAG_NONE 0U
#define MBIM_SMS_STATUS_FLAG_MESSAGE_STORE_FULL 1U
#define MBIM_SMS_STATUS_FLAG_NEW_MESSAGE 2U
#define MBIM_MESSAGE_INDEX_NONE 0U
#define MBIM_SMS_PDU_RECORD_FIXED_SIZE 16U
#define MBIM_SMS_MAX_PDU_BYTES 183U

#endif
