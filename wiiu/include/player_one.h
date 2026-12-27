// Which controller is player 1: the first one a button or stick is used on. Another one takes over when a button is
// pressed on it while player 1's has been left alone for a moment. When player 1's controller drops out the game
// waits (lost) until a button is pressed on the one to go on with. No hardware here, so the rules can be tested.
#pragma once
#include <cstdint>

struct PlayerOne
{
    struct Device {
        bool connected = false;
        bool bare = false;    // a Wii Remote with nothing plugged in: cannot play
        bool active = false;  // a button held or a stick moved
        std::uint32_t buttons = 0;
    };
    static constexpr int kDevices = 13;  // GamePad, 4 Wii Remotes, 4 Pro Controllers, 4 adapter ports
    static constexpr std::uint32_t kIdleMs = 500, kLostMs = 700;

    int owner = -1;
    bool lost = false;
    std::uint32_t swallow = 0;  // the press that chose the controller does nothing in the game

    // Returns true when player 1 got another controller, or came back.
    bool Update(const Device (&d)[kDevices], std::uint32_t now)
    {
        int pressed = -1, pressedBare = -1, used = -1, usedBare = -1;
        for (int i = 0; i < kDevices; ++i) {
            // Buttons held since it connected don't count.
            const bool fresh = d[i].connected && wasConnected[i] && (d[i].buttons & ~before[i]) != 0;
            wasConnected[i] = d[i].connected;
            before[i] = d[i].connected ? d[i].buttons : 0;
            int &press = d[i].bare ? pressedBare : pressed, &use = d[i].bare ? usedBare : used;
            if (fresh && (press < 0 || i == owner)) press = i;
            if (d[i].connected && d[i].active && use < 0) use = i;
        }
        if (owner < 0) {
            owner = used >= 0 ? used : usedBare;
            lastUsed = now;
            return owner >= 0;
        }
        if (d[owner].connected && !lost) {
            missing = false;
            if (d[owner].active) lastUsed = now;
            if (pressed >= 0 && pressed != owner && (d[owner].bare || now - lastUsed >= kIdleMs)) return Take(pressed, d, now);
            swallow &= d[owner].buttons;
            return false;
        }
        if (!missing) { missing = true; since = now; }
        if (!lost && now - since >= kLostMs) lost = true;
        const int next = pressed >= 0 ? pressed : lost ? pressedBare : -1;
        return next >= 0 && Take(next, d, now);
    }

private:
    bool Take(int next, const Device (&d)[kDevices], std::uint32_t now)
    {
        owner = next;
        lost = missing = false;
        swallow = d[next].buttons;
        lastUsed = now;
        return true;
    }
    bool wasConnected[kDevices]{};
    std::uint32_t before[kDevices]{};
    std::uint32_t lastUsed = 0, since = 0;
    bool missing = false;
};

// Returns 0, or the number of the first rule that doesn't hold.
inline int TestPlayerOne()
{
    using D = PlayerOne::Device;
    enum { Pad = 0, Remote = 1, Pro = 5 };
    PlayerOne p;
    D d[PlayerOne::kDevices]{};
    std::uint32_t t = 0;
    const auto set = [&](int i, bool on, std::uint32_t b, bool moved = false) { d[i].connected = on; d[i].buttons = b; d[i].active = on && (b != 0 || moved); };
    const auto run = [&](std::uint32_t ms) { bool any = false; for (std::uint32_t e = t + ms; t < e; t += 10) any |= p.Update(d, t); return any; };
    d[Remote].bare = true;
    set(Pad, true, 0); set(Pro, true, 0);
    if (run(100) || p.owner != -1) return 1;
    set(Pad, true, 1); run(50); if (p.owner != Pad || p.swallow != 0) return 2;     // first one used
    set(Pro, true, 2); run(50); if (p.owner != Pad) return 3;                       // player 1 is busy
    set(Pad, true, 0); run(1000); if (p.owner != Pad) return 4;                     // held since before: no new press
    set(Pro, true, 0, true); run(1000); if (p.owner != Pad) return 5;               // a stick alone does nothing
    set(Pro, true, 0); run(20); set(Pro, true, 2); run(20);
    if (p.owner != Pro || p.swallow != 2) return 6;                                 // takes over, press swallowed
    set(Pro, true, 0); run(20); if (p.swallow != 0) return 7;
    set(Remote, true, 0); run(1000); set(Remote, true, 4); run(20); if (p.owner != Pro) return 8;  // bare remote: no
    set(Remote, true, 0); set(Pro, false, 0); run(400); if (p.lost) return 9;       // a short drop-out
    set(Pro, true, 0); run(100); if (p.lost || p.owner != Pro) return 10;
    set(Pro, false, 0); run(800); if (!p.lost) return 11;
    set(Pro, true, 1); run(100); if (!p.lost) return 12;                            // back, but not pressed since
    set(Pro, true, 0); run(20); set(Pro, true, 1); run(20); if (p.lost || p.owner != Pro) return 13;
    set(Pro, false, 0); run(800); set(Pad, true, 8); run(20); if (p.lost || p.owner != Pad || p.swallow != 8) return 14;
    set(Pad, false, 0); run(800); set(Remote, true, 4); run(20); if (p.lost || p.owner != Remote) return 15;
    set(Remote, true, 0); run(20); set(Pad, true, 0); run(20); set(Pad, true, 1); run(20); if (p.owner != Pad) return 16;
    return 0;
}
