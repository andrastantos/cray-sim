//
// server.cpp
// ~~~~~~~~~~
//
// Copyright (c) 2003-2015 Christopher M. Kohlhoff (chris at kohlhoff dot com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//

#include "server.hpp"
#include <utility>
#include <boost/lexical_cast.hpp>

namespace http {
namespace server {

server::server(request_handler &aRequestHandler)
  : io_service_(),
    acceptor_(io_service_),
    connection_manager_(),
    socket_(io_service_),
    request_handler_(aRequestHandler)
{
  // No signals are registered here: Asio would replace the simulator's own handlers, even with no
  // web server configured, because this object is always constructed. The simulator calls stop().
}

void server::setup(const std::string& address, const std::string& port)
{
	// Open the acceptor with the option to reuse the address (i.e. SO_REUSEADDR).
	boost::asio::ip::tcp::endpoint endpoint(boost::asio::ip::tcp::v4(), boost::lexical_cast<short>(port));
	if (address != "*") {
		boost::asio::ip::tcp::resolver resolver(io_service_);
		endpoint = *resolver.resolve(address, port).begin();
	}
	acceptor_.open(endpoint.protocol());
	acceptor_.set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
	acceptor_.bind(endpoint);
	acceptor_.listen();

	do_accept();
}

void server::run()
{
  // The io_service::run() call will block until all asynchronous operations
  // have finished. While the server is running, there is always at least one
  // asynchronous operation outstanding: the asynchronous accept call waiting
  // for new incoming connections.
  io_service_.run();
}

void server::poll()
{
	io_service_.poll();
}

void server::stop()
{
	io_service_.stop();
}

void server::do_accept()
{
  acceptor_.async_accept(socket_,
      [this](boost::system::error_code ec)
      {
        // Check whether the acceptor was closed before this completion
        // handler had a chance to run.
        if (!acceptor_.is_open())
        {
          return;
        }

        if (!ec)
        {
          connection_manager_.start(std::make_shared<connection>(
              std::move(socket_), connection_manager_, request_handler_));
        }

        do_accept();
      });
}

} // namespace server
} // namespace http
