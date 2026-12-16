#pragma once

#include <cerrno>
#include <stdexcept>
#include <string>
#include <sys/socket.h>

inline int parsePort(const char *text)
{
   const std::string input(text);
   std::size_t parsed = 0;
   try
   {
      const int port = std::stoi(input, &parsed);
      if (parsed == input.size() && port >= 1 && port <= 65535)
      {
         return port;
      }
   }
   catch (const std::logic_error &)
   {
      // stoi could not read an int.
   }
   return -1;
}

inline bool sendAll(int sock, const std::string &text)
{
   std::size_t sent = 0;
   while (sent < text.size())
   {
      const ssize_t count = send(sock, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
      if (count < 0 && errno == EINTR)
      {
         continue;
      }
      if (count <= 0)
      {
         if (count == 0)
         {
            errno = EPIPE;
         }
         return false;
      }
      sent += count;
   }
   return true;
}
