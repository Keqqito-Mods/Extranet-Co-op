#pragma once
// v0.21.78 (me2-qa 002361, 002074): a conversation's reply wheel left drawn after the conversation is gone. See WheelLE2.cpp.

namespace ME3Coop {
namespace WheelLE2 {

void Tick();   // game thread (PortGame::ProbeTick), host and client

} // namespace WheelLE2
} // namespace ME3Coop
