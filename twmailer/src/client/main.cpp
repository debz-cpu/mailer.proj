// twmailer-client
// Usage: ./twmailer-client <ip> <port>
//
// Reads commands from the keyboard (LOGIN, SEND, LIST, READ, DEL, QUIT),
// asks the user for the needed fields, sends them to the server
// line by line and prints the server's answer.

#include <iostream>       // std::cout, std::cerr, std::cin
#include <string>         // std::string, std::stoi, std::getline
#include <cstdlib>        // EXIT_SUCCESS, EXIT_FAILURE
#include <cstdio>         // perror
#include <cstring>        // memset
#include <sys/socket.h>   // socket, connect, send, recv
#include <netinet/in.h>   // sockaddr_in, htons
#include <arpa/inet.h>    // inet_pton
#include <unistd.h>       // close
#include <termios.h>      // tcgetattr, tcsetattr: hide the password while typing
#include <cerrno>         // errno, EINTR
#include <stdexcept>      // exceptions thrown by std::stoi

////////////////////////////////////////////////
// helpers
int parsePort(const char *text);
bool readline(int sock, std::string &line);
bool sendLine(int sock, const std::string &text);
bool askLine(const std::string &prompt, std::string &input);
bool isAllDigits(const std::string &text);
bool askPassword(const std::string &prompt, std::string &password);

// command handlers (return false if the connection to the server is lost)
bool doLogin(int sock, bool &loggedIn);
bool doSend(int sock);
bool doList(int sock);
bool doRead(int sock);
bool doDel(int sock);

int main(int argc, char *argv[])
{
   // ===== Step C1: validate arguments =====
   // Expected: ./twmailer-client <ip> <port>
   if (argc != 3)
   {
      std::cerr << "Usage: " << argv[0] << " <ip> <port>\n";
      return EXIT_FAILURE;
   }

   std::string ip = argv[1];

   const int port = parsePort(argv[2]);
   if (port == -1)
   {
      std::cerr << "Error: expected a port from 1 to 65535, got: " << argv[2] << "\n";
      return EXIT_FAILURE;
   }

   // ===== Step C2: build the server address =====
   struct sockaddr_in server_addr;
   memset(&server_addr, 0, sizeof(server_addr)); // clear leftover memory
   server_addr.sin_family = AF_INET;             // IPv4
   server_addr.sin_port = htons(port);           // port in network byte order

   // "127.0.0.1" -> 4 bytes; returns 1 on success, 0 if not a valid IPv4 address
   if (inet_pton(AF_INET, ip.c_str(), &server_addr.sin_addr) != 1)
   {
      std::cerr << "Error: invalid IP address: " << ip << "\n";
      return EXIT_FAILURE;
   }

   // ===== Step C3: create socket and connect =====
   int sock = socket(AF_INET, SOCK_STREAM, 0);
   if (sock == -1)
   {
      perror("socket");
      return EXIT_FAILURE;
   }

   // TCP handshake: on the server side, accept() returns now
   if (connect(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) == -1)
   {
      perror("connect"); // e.g. "Connection refused" if no server runs
      close(sock);
      return EXIT_FAILURE;
   }
   std::cout << "Connected to " << ip << ":" << port << "\n";
   std::cout << "Commands: LOGIN, SEND, LIST, READ, DEL, QUIT\n";

   // ===== Step C4: command loop =====
   bool loggedIn = false; // true after a successful LOGIN (server keeps the real session)
   while (true)
   {
      std::string command;
      if (!askLine(">> ", command))
      {
         command = "QUIT"; // Ctrl+D (end of input) -> leave cleanly
      }

      if (command == "QUIT")
      {
         sendLine(sock, "QUIT"); // server does not answer QUIT
         break;
      }

      bool connectionOk = true;
      if (command == "LOGIN")
      {
         connectionOk = doLogin(sock, loggedIn);
      }
      else if (!loggedIn && (command == "SEND" || command == "LIST" ||
                             command == "READ" || command == "DEL"))
      {
         // checked locally, nothing is sent -> client and server stay in sync
         std::cout << "Please LOGIN first.\n";
      }
      else if (command == "SEND")
      {
         connectionOk = doSend(sock);
      }
      else if (command == "LIST")
      {
         connectionOk = doList(sock);
      }
      else if (command == "READ")
      {
         connectionOk = doRead(sock);
      }
      else if (command == "DEL")
      {
         connectionOk = doDel(sock);
      }
      else
      {
         // checked locally, nothing is sent to the server
         std::cout << "Unknown command. Use LOGIN, SEND, LIST, READ, DEL or QUIT.\n";
      }

      if (!connectionOk)
      {
         std::cerr << "Connection to the server lost.\n";
         break;
      }
   }

   // ===== cleanup =====
   close(sock);
   return EXIT_SUCCESS;
}

int parsePort(const char *text)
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

/////////////////////////////////////////////////////////
// Reads ONE line from the socket, byte by byte, until '\n'.
// Same function as in the server: TCP is a byte stream without message borders.
// Returns false if the server closed the connection (0) or an error happened (-1).
bool readline(int sock, std::string &line)
{
   line.clear();
   while (true)
   {
      char c;
      ssize_t n = recv(sock, &c, 1, 0);
      if (n == -1 && errno == EINTR)
      {
         continue;
      }
      if (n <= 0)
      {
         return false;
      }
      if (c == '\n')
      {
         return true;
      }
      else if (c == '\r')
      {
         continue;
      }
      else
      {
         line += c;
      }
   }
}

/////////////////////////////////////////////////////////
// Sends one protocol line (text + '\n') to the server.
// send() may send fewer bytes than asked (e.g. for long lines),
// so we loop until everything is sent.
bool sendLine(int sock, const std::string &text)
{
   const std::string data = text + "\n";
   std::size_t sent = 0;
   while (sent < data.size())
   {
      const ssize_t count = send(sock, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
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
         perror("send");
         return false;
      }
      sent += count;
   }
   return true;
}

/////////////////////////////////////////////////////////
// Prints a prompt and reads one line from the keyboard.
// Returns false on Ctrl+D (end of input).
bool askLine(const std::string &prompt, std::string &input)
{
   std::cout << prompt << std::flush;
   if (!std::getline(std::cin, input))
   {
      return false;
   }
   return true;
}

/////////////////////////////////////////////////////////
// Reads a password from the keyboard WITHOUT showing it on screen.
// Idea from the teacher's mypw.cpp (termios), simplified:
// echo off -> read the line -> echo back on.
bool askPassword(const std::string &prompt, std::string &password)
{
   std::cout << prompt << std::flush;

   // only possible if the input is a real terminal (not a pipe like printf | ...)
   struct termios oldSettings, newSettings;
   bool isTerminal = (tcgetattr(STDIN_FILENO, &oldSettings) == 0);
   if (isTerminal)
   {
      newSettings = oldSettings;
      newSettings.c_lflag &= ~ECHO; // typed characters are no longer shown
      tcsetattr(STDIN_FILENO, TCSANOW, &newSettings);
   }

   bool ok = (bool)std::getline(std::cin, password);

   if (isTerminal)
   {
      tcsetattr(STDIN_FILENO, TCSANOW, &oldSettings); // ALWAYS switch echo back on
   }
   std::cout << "\n"; // Enter was not shown either -> new line ourselves
   return ok;
}

/////////////////////////////////////////////////////////
// true if the text is not empty and contains only digits 0-9
bool isAllDigits(const std::string &text)
{
   if (text.empty())
   {
      return false;
   }
   for (char c : text)
   {
      if (c < '0' || c > '9')
      {
         return false;
      }
   }
   return true;
}

/////////////////////////////////////////////////////////
// LOGIN: asks for FH username + password (hidden), prints OK / ERR.
bool doLogin(int sock, bool &loggedIn)
{
   std::string username, password;
   askLine("Username: ", username);
   askPassword("Password: ", password);

   if (!sendLine(sock, "LOGIN") || !sendLine(sock, username) || !sendLine(sock, password))
   {
      return false;
   }

   std::string answer;
   if (!readline(sock, answer))
   {
      return false;
   }
   std::cout << "<< " << answer << "\n";
   loggedIn = (answer == "OK"); // remember the result for the command check
   return true;
}

/////////////////////////////////////////////////////////
// SEND: asks for receiver, subject and the message (sender = logged-in user),
// sends everything and prints the server's answer (OK / ERR).
bool doSend(int sock)
{
   std::string receiver, subject;
   askLine("Receiver: ", receiver);
   askLine("Subject: ", subject);

   if (!sendLine(sock, "SEND") || !sendLine(sock, receiver) || !sendLine(sock, subject))
   {
      return false;
   }

   // message body: any number of lines, a line with only "." ends it
   std::cout << "Message (end with a line containing only '.'):\n";
   std::string line;
   while (true)
   {
      if (!askLine("", line))
      {
         line = "."; // Ctrl+D also ends the message
      }
      if (!sendLine(sock, line))
      {
         return false;
      }
      if (line == ".")
      {
         break;
      }
   }

   std::string answer;
   if (!readline(sock, answer))
   {
      return false;
   }
   std::cout << "<< " << answer << "\n";
   return true;
}

/////////////////////////////////////////////////////////
// LIST: prints the count and all subjects of the logged-in user.
bool doList(int sock)
{
   if (!sendLine(sock, "LIST"))
   {
      return false;
   }

   // first line = number of messages
   std::string countText;
   if (!readline(sock, countText))
   {
      return false;
   }
   if (!isAllDigits(countText))
   {
      std::cout << "<< unexpected answer: " << countText << "\n";
      return true;
   }

   int count = std::stoi(countText);
   std::cout << "<< " << count << " message(s)\n";

   // then exactly <count> subject lines
   for (int i = 1; i <= count; i++)
   {
      std::string subject;
      if (!readline(sock, subject))
      {
         return false;
      }
      std::cout << "   " << i << ": " << subject << "\n";
   }
   return true;
}

/////////////////////////////////////////////////////////
// READ: asks for the message number,
// prints the whole message (server ends it with a "." line).
bool doRead(int sock)
{
   std::string number;
   askLine("Message number: ", number);

   if (!sendLine(sock, "READ") || !sendLine(sock, number))
   {
      return false;
   }

   std::string answer;
   if (!readline(sock, answer))
   {
      return false;
   }
   std::cout << "<< " << answer << "\n";
   if (answer != "OK")
   {
      return true; // ERR: nothing more follows
   }

   std::string line;
   // Sender, receiver and subject are always present. A subject may be ".".
   for (int field = 0; field < 3; ++field)
   {
      if (!readline(sock, line))
      {
         return false;
      }
      std::cout << "   " << line << "\n";
   }

   // Only the message body is terminated by a line containing ".".
   while (true)
   {
      if (!readline(sock, line))
      {
         return false;
      }
      if (line == ".")
      {
         break;
      }
      std::cout << "   " << line << "\n";
   }
   return true;
}

/////////////////////////////////////////////////////////
// DEL: asks for the message number, prints OK / ERR.
bool doDel(int sock)
{
   std::string number;
   askLine("Message number: ", number);

   if (!sendLine(sock, "DEL") || !sendLine(sock, number))
   {
      return false;
   }

   std::string answer;
   if (!readline(sock, answer))
   {
      return false;
   }
   std::cout << "<< " << answer << "\n";
   return true;
}
