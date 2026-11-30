/*
 *
 *    Copyright (c) 2026 Project CHIP Authors
 *    All rights reserved.
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 *
 *    Unless required by applicable law or agreed to in writing, software
 *    distributed under the License is distributed on an "AS IS" BASIS,
 *    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *    See the License for the specific language governing permissions and
 *    limitations under the License.
 */
#pragma once

// LED-only experiment; never connect the board to a moving gate in this version.
#include "PWMManager.h"
#include <app/clusters/on-off-server/OnOffCluster.h>
#include <app/data-model/Decode.h>
#include <array>
#include <clusters/ScenesManagement/Commands.h>
#include <data-model-providers/codedriven/CodeDrivenDataModelProvider.h>
#include <lib/core/CHIPPersistentStorageDelegate.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/logging/CHIPLogging.h>
#include <optional>
#include <platform/CHIPDeviceLayer.h>
#include <system/SystemLayer.h>

namespace chip::app::all_devices {
class GatesBenchProvider final : public CodeDrivenDataModelProvider
{
    using Status                          = Protocols::InteractionModel::Status;
    using Result                          = DataModel::ActionReturnStatus;
    using Base                            = CodeDrivenDataModelProvider;
    using OnOffCluster                    = Clusters::OnOffCluster;
    static constexpr uint32_t kPulseMs    = 500;
    static constexpr uint32_t kMatterOnMs = 2000;
    static_assert(kMatterOnMs > kPulseMs);
    static constexpr std::array<PwmManager::EAppPwm, 3> kChannelLeds = { PwmManager::EAppPwm_Red, PwmManager::EAppPwm_Green,
                                                                         PwmManager::EAppPwm_Blue };
    static constexpr char kLockKey[]                                 = "gates/lock-v1";

    struct Channel
    {
        GatesBenchProvider * owner = nullptr;
        EndpointId ep              = 0;
        OnOffCluster * cluster     = nullptr;
        bool active                = false; // Matter ON / command in progress
        bool pulseActive           = false; // LED-only physical pulse
    };

public:
    GatesBenchProvider(PersistentStorageDelegate & storage, AttributePersistenceProvider & attributes) :
        Base(storage, attributes), mStorage(storage)
    {}

    CHIP_ERROR Attach(EndpointId ep, OnOffCluster & cluster)
    {
        VerifyOrReturnError(ep >= 1 && ep <= 4, CHIP_ERROR_INVALID_ARGUMENT);
        if (ep == 4)
        {
            mLockCluster = &cluster;
        }
        else
        {
            mChannels[ep - 1] = Channel{ this, ep, &cluster, false, false };
        }
        return CHIP_NO_ERROR;
    }

    // Called only after Server::Init and before the application begins accepting commands.
    CHIP_ERROR Begin()
    {
        mReady = false;
        VerifyOrReturnError(mLockCluster != nullptr, CHIP_ERROR_INCORRECT_STATE);
        for (auto & ch : mChannels)
        {
            VerifyOrReturnError(ch.cluster != nullptr, CHIP_ERROR_INCORRECT_STATE);
            ch.active      = false;
            ch.pulseActive = false;
            UpdateLed(ch);
            ReturnErrorOnFailure(ch.cluster->SetOnOff(false));
        }
        uint8_t value = 1;
        uint16_t len  = sizeof(value);
        auto err      = mStorage.SyncGetKeyValue(kLockKey, &value, len);
        // Missing, invalid or unreadable storage is locked by default.
        mLocked = !(err == CHIP_NO_ERROR && len == sizeof(value) && value == 0);
        ReturnErrorOnFailure(mLockCluster->SetOnOff(mLocked));
        mReady = true;
        ChipLogProgress(AppServer, "[GATES] V0.8 LED-only; native PWM_FIXED 50%; pulse=%u ms; Matter ON=%u ms; no extra cooldown",
                        unsigned(kPulseMs), unsigned(kMatterOnMs));
        for (const auto & ch : mChannels)
        {
            ChipLogProgress(AppServer, "[GATES] MAP ep=%u name=%s type=trigger state=OFF pwm_pool=%u", unsigned(ch.ep),
                            EndpointName(ch.ep), unsigned(ch.ep - 1));
        }
        ChipLogProgress(AppServer, "[GATES] MAP ep=4 name=Lock state=%s storage=%s", mLocked ? "ON" : "OFF",
                        (err == CHIP_NO_ERROR && len == sizeof(value) && value <= 1) ? "restored" : "default-locked");
        return CHIP_NO_ERROR;
    }

    std::optional<Result> InvokeCommand(const DataModel::InvokeRequest & request, TLV::TLVReader & input,
                                        CommandHandler * handler) override
    {
        const auto ep = request.path.mEndpointId;
        if (ep < 1 || ep > 4)
            return Base::InvokeCommand(request, input, handler);

        // Scene recall may otherwise update the standard OnOff attribute independently.
        if (request.path.mClusterId == Clusters::ScenesManagement::Id &&
            request.path.mCommandId == Clusters::ScenesManagement::Commands::RecallScene::Id)
            return Status::UnsupportedCommand;
        if (request.path.mClusterId != Clusters::OnOff::Id)
            return Base::InvokeCommand(request, input, handler);

        using namespace Clusters::OnOff;
        const auto command = request.path.mCommandId;
        ChipLogProgress(AppServer, "[GATES] RX ep=%u name=%s cmd=%s id=0x%lx lock=%s", unsigned(ep), EndpointName(ep),
                        CommandName(command), static_cast<unsigned long>(command), mLocked ? "ON" : "OFF");
        if (command != Commands::On::Id && command != Commands::Off::Id && command != Commands::Toggle::Id)
            return Status::UnsupportedCommand;
        // Let the generated decoders validate the empty command payload before side effects.
        CHIP_ERROR decode = CHIP_NO_ERROR;
        if (command == Commands::On::Id)
        {
            Commands::On::DecodableType data;
            decode = DataModel::Decode(input, data);
        }
        else if (command == Commands::Off::Id)
        {
            Commands::Off::DecodableType data;
            decode = DataModel::Decode(input, data);
        }
        else
        {
            Commands::Toggle::DecodableType data;
            decode = DataModel::Decode(input, data);
        }
        if (decode != CHIP_NO_ERROR)
            return Status::InvalidCommand;
        if (!mReady)
            return Status::Busy;

        if (ep == 4)
        {
            const bool target = command == Commands::Toggle::Id ? !mLocked : command == Commands::On::Id;
            if (target == mLocked)
            {
                ChipLogProgress(AppServer, "[GATES] ep=4 name=Lock unchanged=%s", mLocked ? "ON" : "OFF");
                return Status::Success;
            }
            const uint8_t value = target ? 1 : 0;
            if (mStorage.SyncSetKeyValue(kLockKey, &value, sizeof(value)) != CHIP_NO_ERROR)
            {
                // Fail closed even if the previous setting was unlocked.
                mLocked = true;
                LogErrorOnFailure(mLockCluster->SetOnOff(true));
                ChipLogError(AppServer, "[GATES] lock storage error; locked in RAM");
                return Status::Failure;
            }
            mLocked = target;
            ChipLogProgress(AppServer, "[GATES] ep=4 name=Lock state=%s storage=saved; triggers=%s", mLocked ? "ON" : "OFF",
                            mLocked ? "blocked" : "allowed");
            return mLockCluster->SetOnOff(mLocked);
        }

        auto & ch = mChannels[ep - 1];
        // OFF is a no-op at idle and cannot cancel an accepted trigger.
        if (command == Commands::Off::Id)
        {
            ChipLogProgress(AppServer, "[GATES] ep=%u name=%s OFF %s", unsigned(ep), EndpointName(ep),
                            ch.active ? "rejected: trigger active" : "ignored: no pulse");
            return ch.active ? Status::Busy : Status::Success;
        }
        if (mLocked)
        {
            ChipLogProgress(AppServer, "[GATES] ep=%u name=%s rejected: locked", unsigned(ep), EndpointName(ep));
            return Status::Busy;
        }
        if (ch.active)
        {
            ChipLogProgress(AppServer, "[GATES] ep=%u name=%s rejected: busy", unsigned(ep), EndpointName(ep));
            return Status::Busy;
        }
        // Allocate both timers first; a timer allocation failure must not light the LED.
        auto & layer = DeviceLayer::SystemLayer();
        if (layer.StartTimer(System::Clock::Milliseconds32(kPulseMs), PulseDone, &ch) != CHIP_NO_ERROR)
            return Status::Failure;
        if (layer.StartTimer(System::Clock::Milliseconds32(kMatterOnMs), MatterDone, &ch) != CHIP_NO_ERROR)
        {
            layer.CancelTimer(PulseDone, &ch);
            ChipLogError(AppServer, "[GATES] ep=%u Matter timer allocation failed", unsigned(ep));
            return Status::Failure;
        }
        const CHIP_ERROR result = ch.cluster->SetOnOff(true);
        if (result != CHIP_NO_ERROR)
        {
            layer.CancelTimer(PulseDone, &ch);
            layer.CancelTimer(MatterDone, &ch);
            LogErrorOnFailure(ch.cluster->SetOnOff(false));
            return result;
        }
        ch.active      = true;
        ch.pulseActive = true;
        UpdateLed(ch);
        ChipLogProgress(AppServer, "[GATES] ep=%u name=%s LED ON (%u ms); Matter ON (%u ms)", unsigned(ep), EndpointName(ep),
                        unsigned(kPulseMs), unsigned(kMatterOnMs));
        return Status::Success;
    }

private:
    static const char * EndpointName(EndpointId ep)
    {
        switch (ep)
        {
        case 1:
            return "Garage 1";
        case 2:
            return "Garage 2";
        case 3:
            return "Barrier";
        case 4:
            return "Lock";
        default:
            return "Unknown";
        }
    }

    static const char * CommandName(CommandId command)
    {
        using namespace Clusters::OnOff;
        switch (command)
        {
        case Commands::On::Id:
            return "ON";
        case Commands::Off::Id:
            return "OFF";
        case Commands::Toggle::Id:
            return "TOGGLE";
        default:
            return "UNKNOWN";
        }
    }

    static void PulseDone(System::Layer *, void * context)
    {
        auto & ch      = *static_cast<Channel *>(context);
        ch.pulseActive = false;
        UpdateLed(ch);
        ChipLogProgress(AppServer, "[GATES] ep=%u name=%s pulse ended; Matter ON remains", unsigned(ch.ep), EndpointName(ch.ep));
    }

    static void MatterDone(System::Layer * layer, void * context)
    {
        auto & ch = *static_cast<Channel *>(context);
        // Defensive cleanup if the pulse callback has not yet been dispatched.
        layer->CancelTimer(PulseDone, &ch);
        ch.pulseActive = false;
        UpdateLed(ch);
        const CHIP_ERROR result = ch.cluster->SetOnOff(false);
        if (result != CHIP_NO_ERROR)
        {
            LogErrorOnFailure(result);
            ChipLogError(AppServer, "[GATES] ep=%u Matter reset failed; trigger blocked until reboot", unsigned(ch.ep));
            return;
        }
        ch.active = false;
        ChipLogProgress(AppServer, "[GATES] ep=%u name=%s Matter OFF; trigger ready", unsigned(ch.ep), EndpointName(ch.ep));
    }

    static void UpdateLed(const Channel & ch)
    {
        // AppTask::LinkPwms maps EP1..3 to PWM pool indices 0..2.
        // The status GPIO LED and EP4 are intentionally not touched.
        // Use the brightness overload used by the upstream lighting application.
        const auto led    = kChannelLeds[ch.ep - 1];
        auto & pwmManager = PwmManager::getInstance();
        if (ch.pulseActive)
        {
            pwmManager.setPwm(led, uint32_t{ 500 });
        }
        else
        {
            pwmManager.setPwm(led, false);
        }
        // The manager returns void; this confirms dispatch, not hardware success.
        ChipLogProgress(AppServer, "[GATES][PWM] ep=%u role=%u request=%s via PwmManager", unsigned(ch.ep), unsigned(led),
                        ch.pulseActive ? "FIXED 500/1000" : "OFF");
    }

    PersistentStorageDelegate & mStorage;
    std::array<Channel, 3> mChannels{};
    OnOffCluster * mLockCluster = nullptr;
    bool mLocked                = true;
    bool mReady                 = false;
};
} // namespace chip::app::all_devices
