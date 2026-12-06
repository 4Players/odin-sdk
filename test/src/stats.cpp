/*
 * 4Players ODIN Stats Example
 *
 * Joins a room with two clients that keep sending a tone to each other and
 * shows the quality of both connections in a terminal UI: the current values
 * next to their average, maximum and course over the last samples.
 *
 * Usage: odin_stats -r <room_id> -s <server_url> -k <access_key>
 *
 * Copyright (c) 4Players GmbH. Licensed under the MIT License; see LICENSE-MIT.
 * SPDX-License-Identifier: MIT
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <cxxopts.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <odin.h>

#include "api.hpp"
#include "utils.hpp"

#if defined(_WIN32)
#include <conio.h>
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

/**
 * The audio format both clients send and receive: 20 ms blocks of mono
 * samples at 48 kHz.
 */
constexpr uint32_t SAMPLE_RATE = 48000;
constexpr uint32_t BLOCK_SAMPLES = SAMPLE_RATE / 50;
constexpr auto BLOCK_DURATION = std::chrono::milliseconds(20);

/**
 * Set by the signal handler to leave the main loop.
 */
static std::atomic<bool> stop_requested{false};

/**
 * Number of samples kept per value, which is also the width of the course
 * drawn for it.
 */
constexpr std::size_t HISTORY_LENGTH = 36;

/**
 * The most recent samples of a value, oldest first.
 */
struct History {
  std::deque<float> samples;

  void add(float sample) {
    samples.push_back(sample);
    if (samples.size() > HISTORY_LENGTH) {
      samples.pop_front();
    }
  }

  float latest() const { return samples.empty() ? 0.0f : samples.back(); }

  float average() const {
    float sum = 0.0f;
    for (float sample : samples) {
      sum += sample;
    }
    return samples.empty() ? 0.0f : sum / static_cast<float>(samples.size());
  }

  float maximum() const { return samples.empty() ? 0.0f : *std::max_element(samples.begin(), samples.end()); }
};

/**
 * A remote peer one of the clients receives audio from, with the statistics
 * of its stream.
 */
struct Peer {
  std::string user_id;
  OpaquePtr<OdinDecoder> decoder{nullptr, &odin_decoder_free};

  History jitter;
  History loss;
  uint64_t packets_received = 0;
  uint64_t packets_lost = 0;
};

/**
 * One of the two clients in the room. Each one sends a tone through its
 * encoder and feeds the audio it receives into a decoder per remote peer.
 */
struct Client {
  std::string user_id;
  float frequency = 440.0f;
  double phase = 0.0;

  OdinRoom *room = nullptr;
  OpaquePtr<OdinEncoder> encoder{nullptr, &odin_encoder_free};

  // written by the room event callbacks, read by the main loop
  std::atomic<api::PeerId> own_peer_id{0};

  // guards the status and peers shared between the room event callbacks and
  // the main loop, which run on different threads
  std::mutex mutex;
  std::string status = "connecting";
  std::map<api::PeerId, Peer> peers;

  // statistics of the connection, only touched by the main loop
  bool connected = false;
  History rtt;
  History loss;
};

/**
 * Helper function to set up and parse specified command-line options using
 * the `cxxopts` library. The parsed result is stored in a global variable.
 */
void init_arguments(int argc, char *argv[]) {
  cxxopts::Options options(PROJECT_NAME, PROJECT_DESCRIPTION);
  options.add_options()
      // --help
      ("h,help", "display available options")
      // --version
      ("v,version", "show version number and exit")
      // --server-url <string>
      ("s,server-url", "server url", cxxopts::value<std::string>()->default_value(ODIN_DEFAULT_GW_ADDR))
      // --room-id <string>
      ("r,room-id", "room to join", cxxopts::value<std::string>()->default_value(ODIN_DEFAULT_ROOM_ID))
      // --interval <seconds>
      ("i,interval", "seconds between two samples", cxxopts::value<uint32_t>()->default_value("1"))
      // --duration <seconds>
      ("n,duration", "seconds to measure for; 0 to run until interrupted", cxxopts::value<uint32_t>()->default_value("0"));
  options.add_options("Authorization")
      // --bypass-gateway
      ("b,bypass-gateway", "bypass gateway and connect to sfu directly")
      // --access-key <string>
      ("k,access-key", "access key to use for local token generation", cxxopts::value<std::string>());

  parse_arguments(options, argc, argv);
}

/**
 * Callback invoked when a voice datagram is received from the room. The
 * datagram is handed to the decoder of the peer it came from right away,
 * because the decoder measures the jitter between the calls to
 * `odin_decoder_push`.
 */
void on_datagram(OdinRoom *, const OdinDatagramProperties *properties, const uint8_t *bytes, uint32_t bytes_length, void *user_data) {
  const auto client = reinterpret_cast<Client *>(user_data);

  std::scoped_lock lock(client->mutex);
  auto &peer = client->peers[properties->peer_id];
  if (!peer.decoder) {
    OdinDecoder *decoder;
    CHECK(odin_decoder_create(SAMPLE_RATE, false, &decoder));
    peer.decoder.reset(decoder);
  }
  if (odin_decoder_push(peer.decoder.get(), bytes, bytes_length) != ODIN_ERROR_SUCCESS) {
    LOG_WARNING("{}: failed to decode datagram from peer {}; {}", client->user_id, properties->peer_id, odin_error_get_last_error());
  }
}

/**
 * Callback invoked when an RPC message is received from the room. This
 * function keeps track of our own peer ID, which the encoder needs, and of
 * the peers in the room, so they can be shown by name.
 */
void on_rpc(OdinRoom *, const char *text, void *user_data) {
  const auto client = reinterpret_cast<Client *>(user_data);
  try {
    nlohmann::json rpc = nlohmann::json::parse(text);
    LOG_DEBUG("{}: received rpc: {}", client->user_id, rpc.dump());

    auto event = rpc.get<api::server::Event>();
    std::scoped_lock lock(client->mutex);
    std::visit(api::visitor{
                   [client](const api::server::Joined &u) {
                     client->own_peer_id.store(u.own_peer_id);
                     client->status = "joined room '" + u.room_id + "'";
                   },
                   [client](const api::server::Left &u) { client->status = "left room; " + u.reason; },
                   [client](const api::server::PeerJoined &u) { client->peers[u.peer_id].user_id = u.user_id; },
                   [client](const api::server::PeerLeft &u) { client->peers.erase(u.peer_id); },
                   [](const api::server::PeerChanged &) {
                     // unused
                   },
                   [](const api::server::NewReconnectToken &) {
                     // unused
                   },
                   [](const api::server::MessageReceived &) {
                     // unused
                   },
                   [client](const api::server::RoomStatusChanged &u) { client->status = "room status changed to '" + u.status + "'"; },
                   [client](const api::server::Error &u) { client->status = "server error: " + u.message; },
               },
               event);

  } catch (const std::exception &e) {
    LOG_WARNING("{}: failed to decode incoming rpc; {}", client->user_id, e.what());
  }
}

/**
 * Sends the next 20 ms of the client's tone. The encoder needs our own peer
 * ID, so it is created once the room was joined.
 */
void send_audio(Client &client) {
  const auto own_peer_id = client.own_peer_id.load();
  if (own_peer_id == 0) {
    return;
  }
  if (!client.encoder) {
    OdinEncoder *encoder;
    CHECK(odin_encoder_create(own_peer_id, SAMPLE_RATE, false, &encoder));
    client.encoder.reset(encoder);
  }

  std::array<float, BLOCK_SAMPLES> samples;
  const double step = 2.0 * std::numbers::pi * client.frequency / static_cast<double>(SAMPLE_RATE);
  for (auto &sample : samples) {
    sample = 0.2f * static_cast<float>(std::sin(client.phase));
    client.phase = std::fmod(client.phase + step, 2.0 * std::numbers::pi);
  }
  CHECK(odin_encoder_push(client.encoder.get(), samples.data(), static_cast<uint32_t>(samples.size())));

  for (;;) {
    uint8_t datagram[2048];
    uint32_t datagram_length = sizeof(datagram);
    const auto result = odin_encoder_pop(client.encoder.get(), datagram, &datagram_length);
    if (result == ODIN_ERROR_NO_DATA) {
      return;
    }
    if (result != ODIN_ERROR_SUCCESS) {
      LOG_ERROR("{}: failed to encode audio datagram to send", client.user_id);
      return;
    }
    // the room may be reconnecting; the next block will be tried again
    odin_room_send_datagram(client.room, datagram, datagram_length);
  }
}

/**
 * Plays the next 20 ms of every peer the client receives. Nothing listens to
 * the samples, but taking them out is what moves the jitter buffers along.
 */
void receive_audio(Client &client) {
  std::array<float, BLOCK_SAMPLES> samples;

  std::scoped_lock lock(client.mutex);
  for (auto &[peer_id, peer] : client.peers) {
    if (peer.decoder) {
      odin_decoder_pop(peer.decoder.get(), samples.data(), static_cast<uint32_t>(samples.size()), nullptr);
    }
  }
}

/**
 * Takes a sample of the statistics of the client's connection and of each
 * stream it receives.
 */
void sample(Client &client) {
  OdinConnectionStats connection;
  client.connected = odin_room_get_connection_stats(client.room, &connection) == ODIN_ERROR_SUCCESS;
  if (client.connected) {
    client.rtt.add(connection.rtt);
    client.loss.add(connection.packet_loss * 100.0f);
  }

  std::scoped_lock lock(client.mutex);
  for (auto &[peer_id, peer] : client.peers) {
    OdinDecoderStats stream;
    if (peer.decoder && odin_decoder_get_stats(peer.decoder.get(), &stream) == ODIN_ERROR_SUCCESS) {
      peer.jitter.add(stream.jitter);
      peer.loss.add(stream.packet_loss * 100.0f);
      peer.packets_received = stream.packets_received;
      peer.packets_lost = stream.packets_lost;
    }
  }
}

/**
 * Minimal cross-platform terminal UI helpers used to render the statistics
 * and to read single key presses without blocking.
 */
namespace tui {

#if !defined(_WIN32)
termios saved_termios;
// whether stdin is a terminal that keys can be read from
bool keyboard = false;
#endif
bool active = false;

void leave() {
  if (!active) {
    return;
  }
  active = false;
#if !defined(_WIN32)
  if (keyboard) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_termios);
  }
#endif
  std::cout << "\x1b[?25h\x1b[?1049l" << std::flush; // show cursor, restore
}

void enter() {
#if defined(_WIN32)
  HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD mode = 0;
  GetConsoleMode(console, &mode);
  SetConsoleMode(console, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
  SetConsoleOutputCP(CP_UTF8); // the charts are drawn with block elements
#else
  // Keys are only read from a terminal, which can be told not to wait for
  // input. With a pipe or a file as stdin, reading would block the audio.
  if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &saved_termios) == 0) {
    termios raw = saved_termios;
    raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    keyboard = tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0;
  }
#endif
  std::cout << "\x1b[?1049h\x1b[?25l" << std::flush; // alt screen, hide cursor
  active = true;

  // make sure the terminal is restored even when the process exits through
  // a failed CHECK or any other call to exit()
  std::atexit(leave);
}

/**
 * Reads a single key without blocking. Returns 0 when no input is available.
 */
char read_key() {
#if defined(_WIN32)
  return _kbhit() ? static_cast<char>(_getch()) : 0;
#else
  char c = 0;
  return keyboard && read(STDIN_FILENO, &c, 1) == 1 ? c : 0;
#endif
}

/**
 * Number of terminal rows a chart is high, and the width of one of the two
 * panels the clients are shown in side by side.
 */
constexpr std::size_t CHART_HEIGHT = 3;
constexpr std::size_t PANEL_WIDTH = HISTORY_LENGTH + 2;

/**
 * A line of a panel. Charts contain characters of several bytes, so the
 * number of columns a line takes on screen is kept next to its text.
 */
struct Line {
  std::string text;
  std::size_t columns;
};

/**
 * Makes a line from plain text, cut off at the width of a panel.
 */
Line text_line(const std::string &text) {
  const auto cut = text.substr(0, PANEL_WIDTH);
  return {cut, cut.size()};
}

/**
 * Draws the course of a value as a bar chart with one column per sample, the
 * newest on the right. The top of the chart is the maximum of the samples,
 * but never below `scale`, so that small changes of a low value do not look
 * dramatic.
 */
void add_chart(std::vector<Line> &lines, const History &history, float scale) {
  // block elements filling one to eight eighths of a cell from the bottom
  static constexpr const char *BLOCKS[] = {
      " ", "\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84", "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88",
  };
  const int steps = static_cast<int>(CHART_HEIGHT) * 8;

  scale = std::max(scale, history.maximum());
  for (int row = static_cast<int>(CHART_HEIGHT) - 1; row >= 0; --row) {
    std::string text = "|";
    text.append(HISTORY_LENGTH - history.samples.size(), ' ');
    for (float sample : history.samples) {
      // a sample of zero still shows as a thin line, to tell it from none
      int height = std::max(1, static_cast<int>(std::lround(static_cast<float>(steps) * sample / scale)));
      text += BLOCKS[std::clamp(height - row * 8, 0, 8)];
    }
    lines.push_back({text + "|", PANEL_WIDTH});
  }
}

/**
 * Adds a value to a panel: a line with its latest sample and the average and
 * maximum of its history, followed by the chart drawn from it.
 */
void add_value(std::vector<Line> &lines, const std::string &label, const History &history, const char *unit, float scale) {
  std::ostringstream title;
  title << std::fixed << std::setprecision(1) << label << ' ' << history.latest() << ' ' << unit << "  avg " << history.average() << "  max "
        << history.maximum();
  lines.push_back(text_line(title.str()));
  add_chart(lines, history, scale);
}

/**
 * Builds the panel of a client: the statistics of its connection, which
 * cover everything it sends, followed by those of each stream it receives.
 */
std::vector<Line> build_panel(Client &client) {
  std::vector<Line> lines;

  std::scoped_lock lock(client.mutex);
  lines.push_back(text_line(client.user_id + " (peer " + std::to_string(client.own_peer_id.load()) + ")  " + client.status));
  if (!client.connected) {
    lines.push_back(text_line("(no connection)"));
    return lines;
  }
  add_value(lines, "rtt", client.rtt, "ms", 50.0f);
  add_value(lines, "loss out", client.loss, "%", 5.0f);

  for (const auto &[peer_id, peer] : client.peers) {
    if (!peer.decoder) {
      continue;
    }
    // the share lost since the start, next to the recent one charted below
    const auto packets = peer.packets_received + peer.packets_lost;
    std::ostringstream stream;
    stream << "from " << (peer.user_id.empty() ? "peer " + std::to_string(peer_id) : peer.user_id) << ": " << peer.packets_lost << " of " << packets
           << " lost (" << std::fixed << std::setprecision(2)
           << (packets == 0 ? 0.0 : 100.0 * static_cast<double>(peer.packets_lost) / static_cast<double>(packets)) << " %)";
    lines.push_back(text_line(stream.str()));
    add_value(lines, "jitter", peer.jitter, "ms", 20.0f);
    add_value(lines, "loss in", peer.loss, "%", 5.0f);
  }
  return lines;
}

/**
 * Renders the panels of both clients side by side into an off-screen buffer
 * and writes it to the terminal in one go to avoid flickering.
 */
void render(std::array<Client, 2> &clients, const std::string &title, std::chrono::seconds elapsed, const std::string &notice) {
  std::ostringstream out;
  out << "\x1b[H"; // move cursor home

  auto line = [&out](const std::string &text) {
    out << text << "\x1b[K\r\n"; // clear to end of line
  };

  std::ostringstream header;
  header << "ODIN Connection Stats Example  |  " << title << "  |  " << std::setfill('0') << std::setw(2) << elapsed.count() / 3600 << ':' << std::setw(2)
         << elapsed.count() / 60 % 60 << ':' << std::setw(2) << elapsed.count() % 60;
  line(header.str());
  line("quit: q  |  charts: last " + std::to_string(HISTORY_LENGTH) + " samples, newest on the right" + (notice.empty() ? "" : "  |  " + notice));
  line("");

  const auto left = build_panel(clients[0]);
  const auto right = build_panel(clients[1]);
  for (std::size_t row = 0; row < std::max(left.size(), right.size()); ++row) {
    std::string text;
    std::size_t columns = 0;
    if (row < left.size()) {
      text = left[row].text;
      columns = left[row].columns;
    }
    if (row < right.size()) {
      text.append(PANEL_WIDTH - columns + 2, ' ');
      text += right[row].text;
    }
    line(text);
  }

  out << "\x1b[J"; // clear rest of screen
  std::cout << out.str() << std::flush;
}

} // namespace tui

/**
 * The entry point of the program.
 */
int main(int argc, char *argv[]) {
  /**
   * Parse command-line options into globally available arguments.
   */
  init_arguments(argc, argv);

  /**
   * Create and configure a default logger instance, but only let it report
   * errors to not interfere with the terminal UI.
   */
  spdlog::set_default_logger(spdlog::stdout_color_mt(PROJECT_NAME));
  spdlog::set_level(spdlog::level::err);

  /**
   * Initialize the ODIN Voice runtime.
   */
  CHECK(odin_initialize(ODIN_VERSION));

  /**
   * Grab command-line arguments.
   */
  auto room_id = get_argument<std::string>("room-id");
  auto gateway = get_argument<std::string>("server-url");
  auto interval = std::max<uint32_t>(get_argument<uint32_t>("interval"), 1);
  auto duration = get_argument<uint32_t>("duration");

  /**
   * Prepare a token generator to authenticate both clients.
   *
   * ====== IMPORTANT ======
   * Token generation should always be done on the server side, to prevent
   * sensitive information from being leaked to unauthorized parties. This
   * functionality is provided in this client for testing and demonstration
   * purposes only.
   *
   * ======== TL;DR ========
   * Production code should NEVER EVER generate tokens for authentication or
   * ship your access key on the client side!
   */
  std::string access_key;
  if (!has_argument("access-key")) {
    if (auto e = read_access_key_file(ODIN_ACCESS_KEY_FILE, access_key); e) {
      LOG_WARNING("failed to read existing access key from '{}'; {}", ODIN_ACCESS_KEY_FILE, e.message());
    }
  } else {
    access_key = get_argument<std::string>("access-key");
  }
  auto token_generator = get_token_generator(access_key);
  if (auto e = write_access_key_file(ODIN_ACCESS_KEY_FILE, access_key); e) {
    LOG_WARNING("failed to write access key to '{}'; {}", ODIN_ACCESS_KEY_FILE, e.message());
  }

  /**
   * Join the room twice. Each client gets a room token and a connection of
   * its own, so the statistics show both directions between them.
   */
  std::array<Client, 2> clients;
  clients[0].user_id = "Alice";
  clients[0].frequency = 440.0f;
  clients[1].user_id = "Bob";
  clients[1].frequency = 660.0f;

  for (auto &client : clients) {
    nlohmann::json authentication = nlohmann::json::object({
        {"token", generate_token(token_generator, room_id, client.user_id)},
        {"room_id", room_id},
    });
    OdinRoomEvents events{
        .on_datagram = &on_datagram,
        .on_rpc = &on_rpc,
        .on_socket = nullptr,
        .user_data = reinterpret_cast<void *>(&client),
    };
    CHECK(odin_room_create(gateway.data(), authentication.dump().data(), &events, nullptr, &client.room));
  }
  token_generator.reset();

  /**
   * Send and receive audio at a fixed interval until interrupted or the
   * duration is over, taking a sample of the statistics once per interval and
   * redrawing the terminal UI several times a second.
   */
  tui::enter();
  std::signal(SIGINT, [](int) { stop_requested.store(true); });
  std::signal(SIGTERM, [](int) { stop_requested.store(true); });

  const auto title = "room '" + room_id + "' on " + gateway;
  const auto started = std::chrono::steady_clock::now();
  const auto sample_every = std::chrono::seconds(interval);
  auto next_block = started;
  auto next_sample = started + sample_every;
  std::string notice;

  for (uint64_t block = 0; !stop_requested.load(); ++block) {
    next_block += BLOCK_DURATION;
    std::this_thread::sleep_until(next_block);

    // After a stall, e.g. under load or when the machine was suspended, the
    // blocks that were missed are left out. Sending them in one go would put
    // a burst on the network that the statistics then report.
    const auto now = std::chrono::steady_clock::now();
    if (const auto missed = (now - next_block) / BLOCK_DURATION; missed > 0) {
      next_block += missed * BLOCK_DURATION;
      notice = "fell behind and left out " + std::to_string(missed * BLOCK_DURATION.count()) + " ms of audio";
    }

    for (char key; (key = tui::read_key()) != 0;) {
      if (key == 'q') {
        stop_requested.store(true);
      }
    }

    for (auto &client : clients) {
      send_audio(client);
      receive_audio(client);
    }
    if (now >= next_sample) {
      for (auto &client : clients) {
        sample(client);
      }
      // samples are not caught up on either
      next_sample = std::max(next_sample + sample_every, now + sample_every / 2);
    }
    if (block % 10 == 0) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - started);
      tui::render(clients, title, elapsed, notice); // redraw at 5 fps
    }
    if (duration != 0 && now - started >= std::chrono::seconds(duration)) {
      break;
    }
  }

  tui::leave();

  /**
   * Disconnect from the room. Closing it stops the event callbacks, after
   * which the encoders and decoders can be released.
   */
  for (auto &client : clients) {
    odin_room_close(client.room);
    odin_room_free(client.room);
    client.encoder.reset();
    std::scoped_lock lock(client.mutex);
    client.peers.clear();
  }

  /*
   * Shutdown the ODIN Voice runtime.
   */
  odin_shutdown();

  return EXIT_SUCCESS;
}
