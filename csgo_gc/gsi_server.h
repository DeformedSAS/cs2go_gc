#pragma once

// tiny http server that receives the game's "game state integration" posts.
// binds to 127.0.0.1 only and runs on its own detached thread

namespace GsiServer
{

// called on the server thread with the json body of every post
using Handler = void (*)(std::string_view body);

// returns false if the port couldn't be bound
bool Start(uint16_t port, Handler handler);

} // namespace GsiServer
