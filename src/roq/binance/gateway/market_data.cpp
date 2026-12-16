/* Copyright (c) 2017-2027, Hans Erik Thrane */

#include "roq/binance/gateway/market_data.hpp"

#include "roq/mask.hpp"

#include "roq/utils/safe_cast.hpp"

#include "roq/utils/charconv/to_string.hpp"

#include "roq/utils/exceptions/unhandled.hpp"

#include "roq/utils/metrics/factory.hpp"

using namespace std::literals;

namespace roq {
namespace binance {
namespace gateway {

// === CONSTANTS ===

namespace {
auto const NAME = "md"sv;

auto const SUPPORTS_PRIMARY = Mask{
    SupportType::TOP_OF_BOOK,
    SupportType::MARKET_BY_PRICE,
    SupportType::TRADE_SUMMARY,
    SupportType::STATISTICS,
};

auto const SUPPORTS_SECONDARY = Mask{
    SupportType::TOP_OF_BOOK,
    SupportType::MARKET_BY_PRICE,
};

uint64_t const REQUEST_ID = 1'000'000;

size_t const MAX_DECODE_BUFFER_DEPTH = 1;
}  // namespace

// === HELPERS ===

namespace {
auto create_name(auto stream_id, auto priority) {
  auto result = fmt::format("{}:{}"sv, stream_id, NAME);
  switch (priority) {
    using enum Priority;
    case UNDEFINED:
      break;
    case PRIMARY:
      result.append(":1"sv);
      break;
    case SECONDARY:
      result.append(":2"sv);
      break;
  }
  return result;
}

auto create_connection(auto &handler, auto &settings, auto &context, auto &shared) {
  auto uri = settings.ws.uri;
  auto config = web::socket::Client::Config{
      // connection
      .interface = {},
      .uris = {&uri, 1},
      .host = settings.ws.host,
      .validate_certificate = settings.net.tls_validate_certificate,
      // connection manager
      .connection_timeout = settings.net.connection_timeout,
      .disconnect_on_idle_timeout = settings.net.disconnect_on_idle_timeout,
      .always_reconnect = true,
      // proxy
      .proxy = {},
      // http
      .user_agent = ROQ_PACKAGE_NAME,
      .request_timeout = {},
      .ping_frequency = settings.ws.ping_freq,
      // implementation
      .decode_buffer_size = settings.misc.decode_buffer_size,
      .encode_buffer_size = settings.misc.encode_buffer_size,
  };
  return web::socket::Client::create(handler, context, config, shared.throttle, []() { return std::string(); });
}

struct create_metrics final : public utils::metrics::Factory {
  create_metrics(auto &settings, auto &group, auto const &function) : utils::metrics::Factory{settings.app.name, group, function} {}
};

auto get_supports(auto priority) {
  switch (priority) {
    using enum Priority;
    case UNDEFINED:
      log::fatal("Unexpected"sv);
      break;
    case PRIMARY:
      break;
    case SECONDARY:
      return SUPPORTS_SECONDARY;
  }
  return SUPPORTS_PRIMARY;
}
}  // namespace

// === IMPLEMENTATION ===

MarketData::MarketData(Handler &handler, io::Context &context, uint16_t stream_id, Priority priority, Shared &shared, size_t index)
    : server::MarketDataStream{stream_id, {}, get_supports(priority)}, handler_{handler}, priority_{priority}, name_{create_name(stream_id, priority_)},
      index_{index}, connection_{create_connection(*this, shared.settings, context, shared)},
      decode_buffer_{shared.settings.misc.decode_buffer_size, MAX_DECODE_BUFFER_DEPTH}, request_id_{static_cast<uint64_t>(stream_id) * REQUEST_ID},
      counter_{
          .disconnect = create_metrics(shared.settings, name_, "disconnect"sv),
          .total_bytes_received = create_metrics(shared.settings, name_, "total_bytes_received"sv),
      },
      profile_{
          .parse = create_metrics(shared.settings, name_, "parse"sv),
          .error = create_metrics(shared.settings, name_, "error"sv),
          .result = create_metrics(shared.settings, name_, "result"sv),
          .server_shutdown = create_metrics(shared.settings, name_, "server_shutdown"sv),
          .agg_trade = create_metrics(shared.settings, name_, "agg_trade"sv),
          .trade = create_metrics(shared.settings, name_, "trade"sv),
          .mini_ticker = create_metrics(shared.settings, name_, "mini_ticker"sv),
          .book_ticker = create_metrics(shared.settings, name_, "book_ticker"sv),
          .depth = create_metrics(shared.settings, name_, "depth"sv),
          .depth_update = create_metrics(shared.settings, name_, "depth_update"sv),
      },
      latency_{
          .ping = create_metrics(shared.settings, name_, "ping"sv),
          .heartbeat = create_metrics(shared.settings, name_, "heartbeat"sv),
      },
      shared_{shared}, subscribe_queue_{shared_.rate_limiter} {
}

// server::Stream

void MarketData::operator()(metrics::Writer &writer) const {
  writer
      // counter
      .write(counter_.disconnect, metrics::Type::COUNTER)
      .write(counter_.total_bytes_received, metrics::Type::COUNTER)
      // profile
      .write(profile_.parse, metrics::Type::PROFILE)
      .write(profile_.error, metrics::Type::PROFILE)
      .write(profile_.result, metrics::Type::PROFILE)
      .write(profile_.server_shutdown, metrics::Type::PROFILE)
      .write(profile_.agg_trade, metrics::Type::PROFILE)
      .write(profile_.trade, metrics::Type::PROFILE)
      .write(profile_.mini_ticker, metrics::Type::PROFILE)
      .write(profile_.book_ticker, metrics::Type::PROFILE)
      .write(profile_.depth, metrics::Type::PROFILE)
      .write(profile_.depth_update, metrics::Type::PROFILE)
      // latency
      .write(latency_.ping, metrics::Type::LATENCY)
      .write(latency_.heartbeat, metrics::Type::LATENCY);
}

void MarketData::operator()(Trace<Start> const &event) {
  (*connection_)(event);
}

void MarketData::operator()(Trace<Stop> const &event) {
  (*connection_)(event);
}

void MarketData::operator()(Trace<Timer> const &event) {
  auto &[trace_info, timer] = event;
  if ((*connection_)(event)) {
    if (ready()) {
      check_subscribe_queue(trace_info);
    }
  }
}

void MarketData::operator()(Trace<ConnectionStatus> const &event, std::string_view const &reason) {
  auto &[trace_info, connection_status] = event;
  if (update(connection_status, reason)) {
    auto stream_status = StreamStatus{
        .stream_id = stream_id,
        .account = account,
        .supports = supports,
        .transport = Transport::TCP,
        .protocol = Protocol::WS,
        .encoding = {Encoding::JSON},
        .priority = priority_,
        .connection_status = connection_status,
        .reason = reason,
        .interface = (*connection_).get_interface(),
        .proxy = (*connection_).get_proxy(),
        .peer = (*connection_).get_current_peer(),
        .authority = (*connection_).get_current_authority(),
        .path = (*connection_).get_current_path(),
    };
    log::info("stream_status={}"sv, stream_status);
    create_trace_and_dispatch(shared_.dispatcher, trace_info, stream_status);
  }
}

// server::MarketDataStream

void MarketData::subscribe(size_t start_from) {
  if (ready()) {
    subscribe(shared_.symbols.get_slice(index_, start_from));
  }
}

// web::socket::Client::Handler

void MarketData::operator()(Trace<web::socket::Connected> const &) {
}

void MarketData::operator()(Trace<web::socket::Disconnected> const &event) {
  auto &[trace_info, disconnected] = event;
  ++counter_.disconnect;
  publish(trace_info, ConnectionStatus::DISCONNECTED);
  subscribe_queue_.clear();
}

void MarketData::operator()(Trace<web::socket::Ready> const &event) {
  auto &[trace_info, connected] = event;
  publish(trace_info, ConnectionStatus::READY);
  subscribe();
}

void MarketData::operator()(Trace<web::socket::Close> const &event) {
  auto &[trace_info, close] = event;
  log::warn("close={}"sv, close);
}

void MarketData::operator()(Trace<web::socket::Latency> const &event) {
  auto &[trace_info, latency] = event;
  auto external_latency = ExternalLatency{
      .stream_id = stream_id,
      .account = account,
      .latency = latency.sample,
  };
  create_trace_and_dispatch(shared_.dispatcher, trace_info, external_latency);
  latency_.ping.update(latency.sample);
}

void MarketData::operator()(Trace<web::socket::Text> const &event) {
  auto &[trace_info, text] = event;
  parse(trace_info, text.payload);
  counter_.total_bytes_received.update((*connection_).total_bytes_received());
}

void MarketData::operator()(Trace<web::socket::Binary> const &) {
  log::fatal("Unexpected"sv);
}

// protocol::json::MarketStreamParser::Handler

void MarketData::operator()(Trace<protocol::json::Error> const &event, int64_t id) {
  profile_.error([&]() {
    auto &[trace_info, error] = event;
    log::warn("error={}, id={}"sv, error, id);
  });
}

void MarketData::operator()(Trace<protocol::json::Result> const &event, int64_t id) {
  profile_.result([&]() {
    auto &[trace_info, result] = event;
    log::info<5>("result={}"sv, result);
    if (std::empty(result.result)) {
      log::info<1>("error={}, id={}"sv, result, id);
    } else {
      log::warn("error={}, id={}"sv, result, id);
    }
  });
}

void MarketData::operator()(Trace<protocol::json::ServerShutdown> const &event) {
  profile_.server_shutdown([&]() {
    auto &[trace_info, server_shutdown] = event;
    log::info("server_shutdown={}"sv, server_shutdown);
    log::warn("*** DISCONNECT: SERVER SHUTDOWN ***"sv);
    (*connection_).close();
  });
}

void MarketData::operator()(Trace<protocol::json::AggTrade> const &event) {
  profile_.agg_trade([&]() {
    auto &[trace_info, agg_trade] = event;
    log::info<3>("agg_trade={}"sv, agg_trade);
    (*connection_).touch(trace_info.source_receive_time);
    auto side = agg_trade.data.buyer_is_maker ? Side::SELL : Side::BUY;
    auto trade = Trade{
        .trade_conditions = {},
        .trade_type = {},
        .side = side,
        .price = agg_trade.data.price,
        .quantity = agg_trade.data.quantity,
        .trade_id = {},
        .taker_order_id = {},
        .maker_order_id = {},
    };
    utils::charconv::to_string(std::back_inserter(trade.trade_id), agg_trade.data.agg_trade_id);
    auto trade_summary = TradeSummary{
        .stream_id = stream_id,
        .exchange = shared_.settings.exchange,
        .symbol = agg_trade.data.symbol,
        .trades = {&trade, 1},
        .exchange_time_utc = agg_trade.data.trade_time,
        .exchange_sequence = {},
        .sending_time_utc = agg_trade.data.event_time,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, trade_summary, true);
  });
}

void MarketData::operator()(Trace<protocol::json::Trade> const &event) {
  profile_.trade([&]() {
    auto &[trace_info, trade] = event;
    log::info<3>("trade={}"sv, trade);
    (*connection_).touch(trace_info.source_receive_time);
    auto side = trade.data.buyer_is_maker ? Side::SELL : Side::BUY;
    auto trade_2 = Trade{
        .trade_conditions = {},
        .trade_type = {},
        .side = side,
        .price = trade.data.price,
        .quantity = trade.data.quantity,
        .trade_id = {},
        .taker_order_id = {},
        .maker_order_id = {},
    };
    utils::charconv::to_string(std::back_inserter(trade_2.trade_id), trade.data.trade_id);
    auto trade_summary = TradeSummary{
        .stream_id = stream_id,
        .exchange = shared_.settings.exchange,
        .symbol = trade.data.symbol,
        .trades = {&trade_2, 1},
        .exchange_time_utc = trade.data.trade_time,
        .exchange_sequence = {},
        .sending_time_utc = trade.data.event_time,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, trade_summary, true);
  });
}

void MarketData::operator()(Trace<protocol::json::MiniTicker> const &event) {
  profile_.mini_ticker([&]() {
    auto &[trace_info, mini_ticker] = event;
    log::info<3>("mini_ticker={}"sv, mini_ticker);
    (*connection_).touch(trace_info.source_receive_time);
    std::array<Statistics, 4> statistics{{
        {
            .type = StatisticsType::HIGHEST_TRADED_PRICE,
            .value = mini_ticker.data.high_price,
        },
        {
            .type = StatisticsType::LOWEST_TRADED_PRICE,
            .value = mini_ticker.data.low_price,
        },
        {
            .type = StatisticsType::OPEN_PRICE,
            .value = mini_ticker.data.open_price,
        },
        {
            .type = StatisticsType::CLOSE_PRICE,
            .value = mini_ticker.data.close_price,
        },
    }};
    auto statistics_update = StatisticsUpdate{
        .stream_id = stream_id,
        .exchange = shared_.settings.exchange,
        .symbol = mini_ticker.data.symbol,
        .statistics = statistics,
        .update_type = UpdateType::INCREMENTAL,
        .exchange_time_utc = {},
        .exchange_sequence = {},
        .sending_time_utc = mini_ticker.data.event_time,
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, statistics_update, true);
  });
}

void MarketData::operator()(Trace<protocol::json::BookTicker> const &event) {
  profile_.book_ticker([&]() {
    auto &[trace_info, book_ticker] = event;
    log::info<3>("book_ticker={}"sv, book_ticker);
    (*connection_).touch(trace_info.source_receive_time);
    auto &instrument = shared_.get_instrument(book_ticker.data.symbol);
    if (!instrument.tob_update(utils::safe_cast(book_ticker.data.order_book_update_id))) {
      return;
    }
    auto top_of_book = TopOfBook{
        .stream_id = stream_id,
        .exchange = shared_.settings.exchange,
        .symbol = book_ticker.data.symbol,
        .layer{
            .bid_price = book_ticker.data.best_bid_price,
            .bid_quantity = book_ticker.data.best_bid_qty,
            .ask_price = book_ticker.data.best_ask_price,
            .ask_quantity = book_ticker.data.best_ask_qty,
        },
        .update_type = UpdateType::SNAPSHOT,
        .exchange_time_utc = {},
        .exchange_sequence = book_ticker.data.order_book_update_id,
        .sending_time_utc = {},
    };
    create_trace_and_dispatch(shared_.dispatcher, trace_info, top_of_book, true);
  });
}

void MarketData::operator()(Trace<protocol::json::Depth> const &, [[maybe_unused]] std::string_view const &symbol) {
  log::fatal("Unexpected"sv);
}

void MarketData::operator()(Trace<protocol::json::DepthUpdate> const &event) {
  profile_.depth_update([&]() {
    auto &[trace_info, depth_update] = event;
    log::info<3>(R"(depth_update={})"sv, depth_update);
    (*connection_).touch(trace_info.source_receive_time);
    auto symbol = depth_update.data.symbol;
    auto first_sequence = depth_update.data.first_update_id;
    auto last_sequence = depth_update.data.final_update_id;
    auto previous_sequence = first_sequence - 1;
    auto &instrument = shared_.get_instrument(symbol);
    if (!instrument.mbp_update(utils::safe_cast(depth_update.data.final_update_id))) {
      return;
    }
    auto &sequencer = instrument.sequencer;
    auto &mbp = shared_.get_mbp();
    auto emplace_back = [](auto &result, auto &value) {
      auto mbp_update = MBPUpdate{
          .price = value.price,
          .quantity = value.qty,
          .implied_quantity = NaN,
          .number_of_orders = {},
          .update_action = {},
          .price_level = {},
      };
      result.emplace_back(std::move(mbp_update));
    };
    for (auto &item : depth_update.data.bids) {
      emplace_back(mbp.bids, item);
    }
    for (auto &item : depth_update.data.asks) {
      emplace_back(mbp.asks, item);
    }
    try {
      auto create_update = [&](auto &bids, auto &asks, auto update_type, auto exchange_sequence) -> MarketByPriceUpdate {
        return {
            .stream_id = stream_id,
            .exchange = shared_.settings.exchange,
            .symbol = symbol,
            .bids = bids,
            .asks = asks,
            .update_type = update_type,
            .exchange_time_utc = {},
            .exchange_sequence = exchange_sequence,
            .sending_time_utc = depth_update.data.event_time,
            .price_precision = {},
            .quantity_precision = {},
            .checksum = {},
        };
      };
      auto publish_update = [&](auto &bids, auto &asks) {
        auto market_by_price_update = create_update(bids, asks, UpdateType::INCREMENTAL, last_sequence);
        create_trace_and_dispatch(shared_.dispatcher, trace_info, market_by_price_update, true, shared_.final_bids, shared_.final_asks);
      };
      auto publish_snapshot = [&](auto &bids, auto &asks, auto sequence, auto retries, auto delay) {
        log::info(
            R"(DEBUG PUBLISH SNAPSHOT symbol="{}", sequence={}, retries={}, delay={})"sv,
            symbol,
            sequence,
            retries,
            std::chrono::duration_cast<std::chrono::milliseconds>(delay));
        auto market_by_price_update = create_update(bids, asks, UpdateType::SNAPSHOT, sequencer.last_sequence());
        auto apply_updates = [&](auto &market_by_price) { sequencer.apply(market_by_price, sequence, false); };
        Trace event{trace_info, market_by_price_update};
        shared_.dispatcher(event, true, apply_updates);
      };
      auto request_snapshot = [&](auto retries) {
        log::info(R"(DEBUG REQUEST SNAPSHOT symbol="{}", retries={})"sv, symbol, retries);
        if (shared_.settings.ws.mbp_request_max_retries && shared_.settings.ws.mbp_request_max_retries < retries) {
          log::fatal(R"(Unexpected: symbol="{}", retries={})"sv, symbol, retries);
        }
        shared_.depth_request_queue.emplace_back(symbol);
      };
      sequencer(trace_info, mbp.bids, mbp.asks, first_sequence, last_sequence, previous_sequence, publish_update, publish_snapshot, request_snapshot);
    } catch (BadState &) {
      log::warn(R"(RESUBSCRIBE symbol="{}")"sv, symbol);
      // XXX HANS publish stale
      sequencer.clear();
      shared_.depth_request_queue.emplace_back(symbol);
    }
  });
}

// helpers

void MarketData::check_subscribe_queue(TraceInfo const &trace_info) {
  auto callback = [&]([[maybe_unused]] auto &trace_info, auto &message) { (*connection_).send_text(message); };
  subscribe_queue_.dispatch(trace_info, callback);
}

void MarketData::subscribe(std::span<Symbol const> const &symbols) {
  if (std::empty(symbols)) {
    return;
  }
  if (priority_ == Priority::PRIMARY) {
    if (shared_.settings.ws.subscribe_trade_details) {
      subscribe(symbols, "trade"sv);
    } else {
      subscribe(symbols, "aggTrade"sv);
    }
    subscribe(symbols, "miniTicker"sv);
  }
  subscribe(symbols, "bookTicker"sv);
  auto frequency = std::chrono::duration_cast<std::chrono::milliseconds>(shared_.settings.ws.subscribe_depth_freq);
  auto depth = fmt::format(R"(depth@{}ms)"sv, frequency.count());
  subscribe(symbols, depth);
  if (shared_.settings.download.time_series_lookback.count()) {
    subscribe(symbols, "kline_1m"sv);
  }
}

void MarketData::subscribe(std::span<Symbol const> const &symbols, std::string_view const &channel) {
  assert(!std::empty(symbols));
  auto id = ++request_id_;
  auto separator = fmt::format(R"(@{}",")"sv, channel);
  auto message = fmt::format(
      R"({{)"
      R"("method":"SUBSCRIBE",)"
      R"("params":["{}@{}"],)"
      R"("id":{})"
      R"(}})"sv,
      fmt::join(symbols, separator),
      channel,
      id);
  subscribe_queue_.emplace_back(message);
}

void MarketData::parse(TraceInfo const &trace_info, std::string_view const &message) {
  profile_.parse([&]() {
    auto log_message = [&]() { log::warn(R"(*** PLEASE REPORT *** message="{}")"sv, message); };
    try {
      if (!protocol::json::MarketStreamParser::dispatch(*this, message, decode_buffer_, trace_info, shared_.settings.app.disable_strict_parsing)) {
        log_message();
      }
    } catch (...) {
      log_message();
      utils::exceptions::Unhandled::terminate();
    }
  });
}

}  // namespace gateway
}  // namespace binance
}  // namespace roq
