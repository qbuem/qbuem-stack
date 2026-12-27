#pragma once

/**
 * @file qbuem/msg.hpp
 * @brief Modules that send each other messages, in one process or in many. All but `expose()`, which needs the web server.
 * @ingroup qbuem_msg
 */

#include <qbuem/msg/blob.hpp>
#include <qbuem/msg/clock.hpp>
#include <qbuem/msg/inbox.hpp>
#include <qbuem/msg/jobs.hpp>
#include <qbuem/msg/link.hpp>
#include <qbuem/msg/retry.hpp>
#include <qbuem/msg/spread.hpp>
#include <qbuem/msg/wire.hpp>
