#pragma once
namespace rs
{
    struct BeaconRadius { float metres = 250.f; bool live = false; };
    BeaconRadius GetBeaconRadius(); // cached loaded base-record value, never a placed reference
    void RefreshBeaconRadius();    // game-thread task only; throttled, logs changes
}
