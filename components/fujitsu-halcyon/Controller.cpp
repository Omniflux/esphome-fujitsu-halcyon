#include "Controller.h"

#include <algorithm>
#include <cmath>

//#include <esp_log.h>
// Log through esphome instead of standard esp logging
#include <esphome/core/log.h>
using esphome::esp_log_printf_;

namespace fujitsu_general::airstage::h {

static const char* TAG = "fujitsu_halcyon";

void Controller::process_uart_data() {
    auto buffer_len = this->uart_available_bytes();
    if (buffer_len >= Packet::FrameSize) {
        Packet::Buffer buffer;

        // Discard partial frame
        if (auto discard = buffer_len % buffer.size()) {
            this->uart_read_bytes(buffer.data(), discard);
            ESP_LOGW(TAG, "Discarded %zu bytes", discard);
        }

        // For each frame
        while (buffer_len) {
            this->uart_read_bytes(buffer.data(), buffer.size());
            buffer_len = this->uart_available_bytes();
            this->process_packet(buffer, buffer_len == 0 /* Indicates final packet on wire */);
        }
    }
}

size_t Controller::uart_available_bytes() {
    return this->callbacks.AvailableBytes ? callbacks.AvailableBytes() : 0;
}

void Controller::uart_read_bytes(uint8_t *buf, size_t length) {
    if (this->callbacks.ReadBytes)
        callbacks.ReadBytes(buf, length);
}

void Controller::uart_write_bytes(const uint8_t *buf, size_t length) {
    if (this->callbacks.WriteBytes)
        callbacks.WriteBytes(buf, length);
}

void Controller::set_initialization_stage(const InitializationStageEnum stage) {
    this->initialization_stage = stage;

    // This callback is not deferred; may need to redesign if it causes a delay beyond the transmit window
    if (this->callbacks.InitializationStage)
        callbacks.InitializationStage(stage);
}

void Controller::process_packet(const Packet::Buffer& buffer, bool lastPacketOnWire) {
    bool error_flag_changed = false;
    std::function<void()> deferred_callback;

    // Parse buffer
    Packet packet(buffer);

    // Save token destination
    if (this->initialization_stage == InitializationStageEnum::FindNextControllerRx) {
        // Controller with address > configured did not transmit
        if (packet.SourceType != AddressTypeEnum::Controller)
            this->next_token_destination_type = AddressTypeEnum::IndoorUnit;

        // Fujitsu RC1 checks for next controller twice (in case of slow booting controller?), but we are only checking once
        this->set_initialization_stage(this->features.Zones ? InitializationStageEnum::ZoneRequestActive : InitializationStageEnum::Complete);
    }

    // Process packets from Indoor Units
    if (packet.SourceType == AddressTypeEnum::IndoorUnit) {
	// skip packets with this flag set
        if (packet.Unknown2 == 1) {
            ESP_LOGW(TAG, "Unknown2 flag set, discarding packet");

	} else {
	  switch (packet.Type) {
            [[likely]] case PacketTypeEnum::Config:
                if (this->initialization_stage == InitializationStageEnum::DetectFeatureSupport) {
                    // Advance to FindNextControllerTx (skip feature negotiation entirely) if
                    // autoconf is disabled, otherwise transition to FeatureRequestTx to send a
                    // FeatureRequest packet when our turn with the token comes around. The
                    // actual transmission and the subsequent transition to FeatureRequestRx
                    // happen later in this function. this->features is already initialized to
                    // DefaultFeatures (or to a user-supplied override via set_features()).
                    if (!this->autoconf)
                        this->set_initialization_stage(InitializationStageEnum::FindNextControllerTx);
                    else
                        this->set_initialization_stage(InitializationStageEnum::FeatureRequestTx);
                }
                else if (this->initialization_stage == InitializationStageEnum::FeatureRequestRx) {
                    // We already transmitted a FeatureRequest and the IU replied with another
                    // Config instead of a Features packet -> the IU does not support feature
                    // negotiation. Fall back to the in-code (or user-supplied) defaults already
                    // present in this->features and proceed.
                    this->set_initialization_stage(InitializationStageEnum::FindNextControllerTx);
                }

                if (this->last_error_flag != packet.Config.IndoorUnit.Error)
                    error_flag_changed = true;

                this->last_error_flag = packet.Config.IndoorUnit.Error;
                this->current_configuration = packet.Config;

                // Include the state of these fields not returned from the Indoor Unit in the callback data
                this->current_configuration.Controller.Temperature = this->changed_configuration.Controller.Temperature;
                this->current_configuration.Controller.UseControllerSensor = this->changed_configuration.Controller.UseControllerSensor;

                if (this->callbacks.Config)
                    deferred_callback = [this](){ this->callbacks.Config(this->current_configuration); };
                break;

            case PacketTypeEnum::Error:
                // A unit without feature negotiation answers the FeatureRequest with an
                // empty error instead of a Features packet. Take it as the answer and
                // carry on with the features already in this->features.
                if (this->initialization_stage == InitializationStageEnum::FeatureRequestRx &&
                    packet.Error.ErrorCode == 0 && packet.Error.ErrorCodeExtended == 0) {
                    ESP_LOGW(TAG, "Indoor unit refused the feature request, using the configured features. Set autoconf: false to stop asking");
                    this->set_initialization_stage(InitializationStageEnum::FindNextControllerTx);
                }

                if (this->callbacks.Error)
                    deferred_callback = [&](){ this->callbacks.Error(packet); };
                break;

            case PacketTypeEnum::Features:
                this->features = packet.Features;
                this->set_initialization_stage(this->features.Zones ? InitializationStageEnum::ZoneRequestEnabled : InitializationStageEnum::FindNextControllerTx);
                break;

            case PacketTypeEnum::Function:
                if (this->callbacks.Function)
                    deferred_callback = [&](){ this->callbacks.Function(packet.Function); };
                break;

            case PacketTypeEnum::Status:
                break;

            case PacketTypeEnum::ZoneConfig:
                this->current_zone_configuration = packet.ZoneConfig;

                if (this->initialization_stage == InitializationStageEnum::ZoneRequestActive)
                    this->set_initialization_stage(InitializationStageEnum::Complete);

                if (this->callbacks.ZoneConfig)
                    deferred_callback = [&](){ this->callbacks.ZoneConfig(this->current_zone_configuration); };
                break;

            case PacketTypeEnum::ZoneFunction:
                this->zones = packet.ZoneFunction.IndoorUnit;

                if (this->initialization_stage == InitializationStageEnum::ZoneRequestEnabled)
                    this->set_initialization_stage(InitializationStageEnum::FindNextControllerTx);
                break;
          }
        }
    } else {
        switch (packet.Type) {
            // Config packet from another controller
            [[likely]] case PacketTypeEnum::Config:
                if (this->callbacks.ControllerConfig)
                    deferred_callback = [&](){ this->callbacks.ControllerConfig(packet.SourceAddress, packet.Config); };
                break;
            default:
                break;
        }
    }

    // Emit a packet if given the token and not processing old packets
    if (lastPacketOnWire && packet.TokenDestinationType == AddressTypeEnum::Controller && packet.TokenDestinationAddress == this->controller_address) {
        Packet tx_packet;
        tx_packet.SourceType = AddressTypeEnum::Controller;
        tx_packet.SourceAddress = this->controller_address;

        if (this->initialization_stage == InitializationStageEnum::FindNextControllerTx) {
            this->next_token_destination_type = AddressTypeEnum::Controller;
            this->set_initialization_stage(InitializationStageEnum::FindNextControllerRx);
        }

        tx_packet.TokenDestinationType = this->next_token_destination_type;
        tx_packet.TokenDestinationAddress = this->next_token_destination_type == AddressTypeEnum::Controller ? this->controller_address + 1 : 1;

        if ((error_flag_changed && this->is_primary_controller()) ||
            (packet.Type == PacketTypeEnum::Error && !this->is_primary_controller()))
            tx_packet.Type = PacketTypeEnum::Error;
        else if (this->initialization_stage == InitializationStageEnum::FeatureRequestTx) {
            tx_packet.Type = PacketTypeEnum::Features;
            // Advance only after the request is actually transmitted, mirroring
            // the FindNextControllerTx -> FindNextControllerRx transition above.
            this->set_initialization_stage(InitializationStageEnum::FeatureRequestRx);
        }
        else if (this->initialization_stage == InitializationStageEnum::ZoneRequestEnabled)
            tx_packet.Type = PacketTypeEnum::ZoneFunction;
        else if (this->initialization_stage == InitializationStageEnum::ZoneRequestActive)
            tx_packet.Type = PacketTypeEnum::ZoneConfig;
        else if (this->zone_configuration_changes.any()) {
            tx_packet.Type = PacketTypeEnum::ZoneConfig;
            tx_packet.ZoneConfig = this->current_zone_configuration;
            tx_packet.ZoneConfig.Controller.Write = true;

            // Overwrite fields last received from Indoor Unit
            for (size_t i = ZoneSettableFields::Zone1Active; i <= ZoneSettableFields::Zone8Active; i++)
                if (this->zone_configuration_changes[i])
                    tx_packet.ZoneConfig.ActiveZones[i] = this->changed_zone_configuration.ActiveZones[i];

            if (this->zone_configuration_changes[ZoneSettableFields::ZoneGroupDayActive])
                tx_packet.ZoneConfig.ActiveZoneGroups.Day = this->changed_zone_configuration.ActiveZoneGroups.Day;

            if (this->zone_configuration_changes[ZoneSettableFields::ZoneGroupNightActive])
                tx_packet.ZoneConfig.ActiveZoneGroups.Night = this->changed_zone_configuration.ActiveZoneGroups.Night;

            this->zone_configuration_changes.reset();
        }
        else if (!this->function_queue.empty()) {
            tx_packet.Type = PacketTypeEnum::Function;
            tx_packet.Function = this->function_queue.front();
            this->function_queue.pop();
        }
        else {
            // First CONFIG packet sent from Fujitsu controller has write flag set, but we do not restore state at this time
            tx_packet.Type = PacketTypeEnum::Config;
            tx_packet.Config = this->current_configuration;
            tx_packet.Config.Controller.Temperature = this->changed_configuration.Controller.Temperature;
            tx_packet.Config.Controller.UseControllerSensor = this->changed_configuration.Controller.UseControllerSensor;

            if (this->configuration_changes.any()) {
                tx_packet.Config.Controller.Write = true;

                // Overwrite fields received from Indoor Unit
                if (this->configuration_changes[SettableFields::Enabled])
                    tx_packet.Config.Enabled = this->changed_configuration.Enabled;

                if (this->configuration_changes[SettableFields::Economy])
                    tx_packet.Config.Economy = this->changed_configuration.Economy;

                if (this->configuration_changes[SettableFields::Setpoint])
                    tx_packet.Config.Setpoint = this->changed_configuration.Setpoint;

                if (this->configuration_changes[SettableFields::TestRun])
                    tx_packet.Config.TestRun = this->changed_configuration.TestRun;

                if (this->configuration_changes[SettableFields::Mode])
                    tx_packet.Config.Mode = this->changed_configuration.Mode;

                if (this->configuration_changes[SettableFields::FanSpeed])
                    tx_packet.Config.FanSpeed = this->changed_configuration.FanSpeed;

                if (this->configuration_changes[SettableFields::SwingVertical])
                    tx_packet.Config.SwingVertical = this->changed_configuration.SwingVertical;

                if (this->configuration_changes[SettableFields::SwingHorizontal])
                    tx_packet.Config.SwingHorizontal = this->changed_configuration.SwingHorizontal;

                // Set fields not returned from Indoor Unit
                if (this->configuration_changes[SettableFields::AdvanceVerticalLouver])
                    tx_packet.Config.Controller.AdvanceVerticalLouver = this->changed_configuration.Controller.AdvanceVerticalLouver;

                if (this->configuration_changes[SettableFields::AdvanceHorizontalLouver])
                    tx_packet.Config.Controller.AdvanceHorizontalLouver = this->changed_configuration.Controller.AdvanceHorizontalLouver;

                if (this->configuration_changes[SettableFields::ResetFilterTimer])
                    tx_packet.Config.Controller.ResetFilterTimer = this->changed_configuration.Controller.ResetFilterTimer;

                if (this->configuration_changes[SettableFields::Maintenance])
                    tx_packet.Config.Controller.Maintenance = this->changed_configuration.Controller.Maintenance;
            }

            this->configuration_changes.reset();

            // Some fields need to be written clear in next tx packet
            if (tx_packet.Config.Controller.ResetFilterTimer) {
                this->changed_configuration.Controller.ResetFilterTimer = false;
                this->configuration_changes[SettableFields::ResetFilterTimer] = true;
            }

            if (tx_packet.Config.Controller.Maintenance) {
                this->changed_configuration.Controller.Maintenance = false;
                this->configuration_changes[SettableFields::Maintenance] = true;
            }
        }

        Packet::Buffer b = tx_packet.to_buffer();
        // TODO Should check have not missed tx window before tx...
        // Need to use RX_TIMEOUT interrupt to get accurate rx timestamp?
        // Can drop lastPacketOnWire check if implemented
        this->uart_write_bytes(b.data(), b.size());
    }

    // Have now (hopefully) transmitted on time so call pending callback
    if (deferred_callback) {
        deferred_callback();
    }
}

void Controller::set_current_temperature(float temperature) {
    // An unavailable source sensor reports NaN. Keep the last good value rather
    // than sending 0 C, which would tell the unit the room is at freezing.
    if (!std::isfinite(temperature))
        return;

    this->changed_configuration.Controller.Temperature = std::clamp(temperature, MinTemperature, MaxTemperature);
    // Do not set configuration_changed flag - does not require write bit set
}

bool Controller::set_enabled(bool enabled, bool ignore_lock) {
    if (!ignore_lock && (this->current_configuration.IndoorUnit.Lock.All || this->current_configuration.IndoorUnit.Lock.Enabled))
        return false;

    this->changed_configuration.Enabled = enabled;
    this->configuration_changes[SettableFields::Enabled] = true;
    return true;
}

bool Controller::set_economy(bool economy, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    this->changed_configuration.Economy = economy;
    this->configuration_changes[SettableFields::Economy] = true;
    return true;
}

bool Controller::set_test_run(bool test_run, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    this->changed_configuration.TestRun = test_run;
    this->configuration_changes[SettableFields::TestRun] = true;
    return true;
}

bool Controller::set_setpoint(uint8_t temperature, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (temperature < MinSetpoint || temperature > MaxSetpoint)
        return false;

    this->changed_configuration.Setpoint = temperature;
    this->configuration_changes[SettableFields::Setpoint] = true;
    return true;
}

bool Controller::set_mode(ModeEnum mode, bool ignore_lock) {
    if (!ignore_lock && (this->current_configuration.IndoorUnit.Lock.All || this->current_configuration.IndoorUnit.Lock.Mode))
        return false;

    switch (mode) {
        case ModeEnum::Fan:
            if (!this->features.Mode.Fan)
                return false;
            break;

        case ModeEnum::Dry:
            if (!this->features.Mode.Dry)
                return false;
            break;

        case ModeEnum::Cool:
            if (!this->features.Mode.Cool)
                return false;
            break;

        case ModeEnum::Heat:
            if (!this->features.Mode.Heat)
                return false;
            break;

        case ModeEnum::Auto:
            if (!this->features.Mode.Auto)
                return false;
            break;
    }

    this->changed_configuration.Mode = mode;
    this->configuration_changes[SettableFields::Mode] = true;
    return true;
}

bool Controller::set_fan_speed(FanSpeedEnum fan_speed, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    switch (fan_speed) {
        case FanSpeedEnum::Auto:
            if (!this->features.FanSpeed.Auto)
                return false;
            break;

        case FanSpeedEnum::Quiet:
            if (!this->features.FanSpeed.Quiet)
                return false;
            break;

        case FanSpeedEnum::Low:
            if (!this->features.FanSpeed.Low)
                return false;
            break;

        case FanSpeedEnum::Medium:
            if (!this->features.FanSpeed.Medium)
                return false;
            break;

        case FanSpeedEnum::High:
            if (!this->features.FanSpeed.High)
                return false;
            break;
    }

    this->changed_configuration.FanSpeed = fan_speed;
    this->configuration_changes[SettableFields::FanSpeed] = true;
    return true;
}

bool Controller::set_vertical_swing(bool swing_vertical, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (!this->features.VerticalLouvers)
        return false;

    this->changed_configuration.SwingVertical = swing_vertical;
    this->configuration_changes[SettableFields::SwingVertical] = true;
    return true;
}

bool Controller::set_horizontal_swing(bool swing_horizontal, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (!this->features.HorizontalLouvers)
        return false;

    this->changed_configuration.SwingHorizontal = swing_horizontal;
    this->configuration_changes[SettableFields::SwingHorizontal] = true;
    return true;
}

bool Controller::advance_vertical_louver(bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (!this->features.VerticalLouvers)
        return false;

    this->changed_configuration.Controller.AdvanceVerticalLouver = true;
    this->configuration_changes[SettableFields::AdvanceVerticalLouver] = true;
    return true;
}

bool Controller::advance_horizontal_louver(bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (!this->features.HorizontalLouvers)
        return false;

    this->changed_configuration.Controller.AdvanceHorizontalLouver = true;
    this->configuration_changes[SettableFields::AdvanceHorizontalLouver] = true;
    return true;
}

bool Controller::use_sensor(bool use_sensor, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (!this->features.SensorSwitching)
        return false;

    this->changed_configuration.Controller.UseControllerSensor = use_sensor;
    // Do not set configuration_changed flag - does not require write bit set
    return true;
}

bool Controller::reset_filter(bool ignore_lock) {
    if (!ignore_lock && (this->current_configuration.IndoorUnit.Lock.All || this->current_configuration.IndoorUnit.Lock.ResetFilterTimer))
        return false;

    if (!this->features.FilterTimer)
        return false;

    this->changed_configuration.Controller.ResetFilterTimer = true;
    this->configuration_changes[SettableFields::ResetFilterTimer] = true;
    return true;
}

bool Controller::maintenance(bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (!this->features.Maintenance)
        return false;

    this->changed_configuration.Controller.Maintenance = true;
    this->configuration_changes[SettableFields::Maintenance] = true;
    return true;
}

bool Controller::set_zone(uint8_t zone, bool active, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    if (zone >= MaxZone || !this->zones.EnabledZones[zone])
        return false;

    // Ensure at least one outlet is open
    if (!active && !this->zones.ZoneCommon) {
        // Merge current and changed zone configurations to determine if any zones will remain active
        auto merged_active_zones = this->current_zone_configuration.ActiveZones;
        if (this->zone_configuration_changes.any())
            for (auto i = 0; i < MaxZone; i++)
                if (this->zone_configuration_changes[i])
                    merged_active_zones[i] = this->changed_zone_configuration.ActiveZones[i];
        merged_active_zones[zone] = active;

        if (merged_active_zones.none())
            return false;
    }

    // Invalidate active zone groups
    this->set_zone_group_day(false, true);
    this->set_zone_group_night(false, true);

    this->changed_zone_configuration.ActiveZones[zone] = active;
    this->zone_configuration_changes[zone] = true;
    return true;
}

bool Controller::set_zone_group_day(bool active, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    this->changed_zone_configuration.ActiveZoneGroups.Day = active;
    this->zone_configuration_changes[ZoneSettableFields::ZoneGroupDayActive] = true;
    return true;
}

bool Controller::set_zone_group_night(bool active, bool ignore_lock) {
    if (!ignore_lock && this->current_configuration.IndoorUnit.Lock.All)
        return false;

    this->changed_zone_configuration.ActiveZoneGroups.Night = active;
    this->zone_configuration_changes[ZoneSettableFields::ZoneGroupNightActive] = true;
    return true;
}

}
