#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <errno.h>
#include <fstream>
#include <vector>
#include <dirent.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <ctime>
#include <functional>
#include <ldap.h> // LDAP login against the FH directory
#include <list>
#include <map>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/signalfd.h>
#include <sys/time.h>
#include <thread>

std::string spoolDir;
std::mutex mailStoreMutex;

const int maxLoginFailures = 3;
const std::time_t blacklistSeconds = 60;
const char *const blacklistFileName = "/.login-blacklist";
std::array<std::mutex, 32> loginIpMutexes;
std::mutex loginStateMutex;
std::map<std::pair<std::string, std::string>, int> loginFailures;
std::map<std::string, std::time_t> blacklistedIps;

struct ClientWorker
{
   explicit ClientWorker(int connectedSocket) : socket(connectedSocket) {}
   const int socket;
   std::atomic<bool> finished{false};
   std::thread thread;
};

enum class LoginResult { accepted, rejected, unavailable };

int parsePort(const char *text);
int openStopSignal();
int openListeningSocket(int port);
int serveClients(int listeningSocket, int stopSignal);
void runClientThread(ClientWorker &worker, const std::string &clientIp);
void clientCommunication(int sock, const std::string &clientIp);

// helpers
bool readline(int sock, std::string &line);
void sendAnswer(int sock, const std::string &text);
bool isValidUsername(const std::string &name);
bool isValidNumber(const std::string &text);
bool ensureDir(const std::string &path);
bool saveMail(const std::string &folder, const std::string &content);
bool loadBlacklist();
std::vector<int> getMailNumbers(const std::string &folder);
bool getMailPath(const std::string &username, const std::string &numberText, std::string &filePath);

// command handlers
void handleSend(int sock, const std::string &sender);
void handleList(int sock, const std::string &username);
void handleRead(int sock, const std::string &username);
void handleDel(int sock, const std::string &username);
void handleLogin(int sock, const std::string &clientIp, std::string &loggedInUser);

int main(int argc, char *argv[])
{

   // exactly 3 words: program, port, spool directory
   if (argc != 3)
   {
      std::cerr << "Usage: " << argv[0] << " <port> <mail-spool-directoryname>" << std::endl;
      return EXIT_FAILURE;
   }

   const int port = parsePort(argv[1]);
   if (port == -1)
   {
      std::cerr << "Error: expected a port from 1 to 65535, got: " << argv[1] << "\n";
      return EXIT_FAILURE;
   }
   spoolDir = argv[2];

   if (!ensureDir(spoolDir) || !loadBlacklist())
   {
      return EXIT_FAILURE;
   }

   const int stopSignal = openStopSignal();
   if (stopSignal == -1)
   {
      return EXIT_FAILURE;
   }
   const int listeningSocket = openListeningSocket(port);
   if (listeningSocket == -1)
   {
      close(stopSignal);
      return EXIT_FAILURE;
   }

   printf("TW-Mailer Pro waiting for connections on port %d...\n", port);
   fflush(stdout);
   const int result = serveClients(listeningSocket, stopSignal);
   close(stopSignal);
   return result;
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

// Block stop signals before starting any workers so main handles them via poll.
int openStopSignal()
{
   sigset_t signals;
   sigemptyset(&signals);
   sigaddset(&signals, SIGINT);
   sigaddset(&signals, SIGTERM);
   const int error = pthread_sigmask(SIG_BLOCK, &signals, nullptr);
   if (error != 0)
   {
      fprintf(stderr, "Cannot block stop signals: %s\n", strerror(error));
      return -1;
   }
   const int stopSignal = signalfd(-1, &signals, SFD_CLOEXEC);
   if (stopSignal == -1)
   {
      perror("signalfd");
   }
   return stopSignal;
}

int openListeningSocket(int port)
{
   // Only the listening socket is nonblocking, so accept cannot stall poll.
   const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
   if (listener == -1)
   {
      perror("socket");
      return -1;
   }
   const int reuseAddress = 1;
   if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuseAddress, sizeof(reuseAddress)) == -1)
   {
      perror("setsockopt SO_REUSEADDR");
      close(listener);
      return -1;
   }

   sockaddr_in address{};
   address.sin_family = AF_INET;
   address.sin_addr.s_addr = htonl(INADDR_ANY);
   address.sin_port = htons(static_cast<unsigned short>(port));
   if (bind(listener, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == -1)
   {
      perror("bind");
      close(listener);
      return -1;
   }
   if (listen(listener, 5) == -1)
   {
      perror("listen");
      close(listener);
      return -1;
   }
   return listener;
}

int serveClients(int listeningSocket, int stopSignal)
{
   // Main owns the sockets and joins each thread before releasing its descriptor.
   std::list<ClientWorker> workers;
   int result = EXIT_SUCCESS;
   while (true)
   {
      for (auto worker = workers.begin(); worker != workers.end();)
      {
         if (worker->finished)
         {
            worker->thread.join();
            close(worker->socket);
            worker = workers.erase(worker);
         }
         else
         {
            ++worker;
         }
      }

      pollfd events[] = {{listeningSocket, POLLIN, 0}, {stopSignal, POLLIN, 0}};
      // Wake periodically to release completed workers even with no new clients.
      const int ready = poll(events, 2, 200);
      if (ready == -1)
      {
         if (errno == EINTR)
         {
            continue;
         }
         perror("poll");
         result = EXIT_FAILURE;
         break;
      }
      if (ready == 0)
      {
         continue;
      }
      if (events[1].revents & POLLIN)
      {
         break;
      }
      if ((events[0].revents | events[1].revents) & (POLLERR | POLLHUP | POLLNVAL))
      {
         fprintf(stderr, "Listening socket or stop signal is unavailable\n");
         result = EXIT_FAILURE;
         break;
      }

      sockaddr_in peer{};
      socklen_t addressLength = sizeof(peer);
      const int clientSocket = accept4(listeningSocket, reinterpret_cast<sockaddr *>(&peer),
                                       &addressLength, SOCK_CLOEXEC);
      if (clientSocket == -1)
      {
         if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED)
         {
            continue;
         }
         perror("accept");
         result = EXIT_FAILURE;
         break;
      }

      char peerIp[INET_ADDRSTRLEN];
      if (inet_ntop(AF_INET, &peer.sin_addr, peerIp, sizeof(peerIp)) == nullptr)
      {
         perror("inet_ntop");
         close(clientSocket);
         continue;
      }
      auto worker = workers.end();
      try
      {
         worker = workers.emplace(workers.end(), clientSocket);
         worker->thread = std::thread(runClientThread, std::ref(*worker), std::string(peerIp));
      }
      catch (const std::exception &error)
      {
         fprintf(stderr, "Could not start client thread: %s\n", error.what());
         if (worker != workers.end())
         {
            workers.erase(worker);
         }
         close(clientSocket);
      }
   }

   close(listeningSocket);
   // Unblock recv/send even for clients that are still connected when we stop.
   for (auto &worker : workers)
   {
      shutdown(worker.socket, SHUT_RDWR);
   }
   for (auto &worker : workers)
   {
      worker.thread.join();
      close(worker.socket);
   }
   return result;
}

void runClientThread(ClientWorker &worker, const std::string &clientIp)
{
   try
   {
      clientCommunication(worker.socket, clientIp);
   }
   catch (const std::exception &error)
   {
      fprintf(stderr, "Client thread for %s failed: %s\n", clientIp.c_str(), error.what());
   }
   shutdown(worker.socket, SHUT_RDWR);
   worker.finished = true;
}

/////////////////////////////////////////////////////////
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
///////////////////////////////////////////////////////////////
bool isValidUsername(const std::string &name)
{
   if (name.empty() || name.size() > 8)
   {
      return false;
   }

   for (char c : name)
   {
      bool isLower = (c >= 'a' && c <= 'z');
      bool isDigit = (c >= '0' && c <= '9');
      if (!isLower && !isDigit)
      {
         return false;
      }
   }

   return true;
}

///////////////////////////////////////////////////////////////
bool sendAll(int sock, const std::string &text)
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

///////////////////////////////////////////////////////////////
// Sends a text to the client and reports an error if it fails.
void sendAnswer(int sock, const std::string &text)
{
   if (!sendAll(sock, text))
   {
      perror("send answer failed");
      shutdown(sock, SHUT_RDWR);
   }
}

///////////////////////////////////////////////////////////////
// Checks that a message number contains only digits, e.g. "2".
// Rejects "", "-1", "2abc" (std::stoi would silently read "2abc" as 2)
// and more than 9 digits (would not fit into an int).
bool isValidNumber(const std::string &text)
{
   if (text.empty() || text.size() > 9)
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

///////////////////////////////////////////////////////////////
// LDAP LOGIN: asks the FH directory whether username + password are correct
// (based on the teacher's myldap.cpp, without the search part)
LoginResult ldapLogin(const std::string &username, const std::string &password)
{
   // 1. create the LDAP handle (no network traffic yet)
   LDAP *ldapHandle = NULL;
   if (ldap_initialize(&ldapHandle, "ldap://ldap.technikum-wien.at:389") != LDAP_SUCCESS)
   {
      fprintf(stderr, "ldap_initialize failed\n");
      return LoginResult::unavailable;
   }

   // 2. Limit network waits and use TLS before sending the password to LDAP.
   int version = LDAP_VERSION3;
   timeval timeout{5, 0};
   if (ldap_set_option(ldapHandle, LDAP_OPT_PROTOCOL_VERSION, &version) != LDAP_OPT_SUCCESS ||
       ldap_set_option(ldapHandle, LDAP_OPT_NETWORK_TIMEOUT, &timeout) != LDAP_OPT_SUCCESS ||
       ldap_set_option(ldapHandle, LDAP_OPT_TIMEOUT, &timeout) != LDAP_OPT_SUCCESS ||
       ldap_start_tls_s(ldapHandle, NULL, NULL) != LDAP_SUCCESS)
   {
      fprintf(stderr, "LDAP setup / TLS failed\n");
      ldap_unbind_ext_s(ldapHandle, NULL, NULL);
      return LoginResult::unavailable;
   }

   // 3. bind = log in as this user. Success = password is correct.
   std::string bindDn = "uid=" + username + ",ou=people,dc=technikum-wien,dc=at";
   BerValue cred;
   cred.bv_val = (char *)password.c_str();
   cred.bv_len = password.size();

   int rc = ldap_sasl_bind_s(ldapHandle, bindDn.c_str(), LDAP_SASL_SIMPLE, &cred, NULL, NULL, NULL);

   // 4. always close the connection (also on wrong password)
   ldap_unbind_ext_s(ldapHandle, NULL, NULL);

   if (rc == LDAP_SUCCESS)
   {
      return LoginResult::accepted;
   }
   if (rc == LDAP_INVALID_CREDENTIALS || rc == LDAP_NO_SUCH_OBJECT ||
       rc == LDAP_INAPPROPRIATE_AUTH)
   {
      return LoginResult::rejected;
   }
   fprintf(stderr, "LDAP bind for '%s' failed: %s\n", username.c_str(), ldap_err2string(rc));
   return LoginResult::unavailable;
}


///////////////////////////////////////////////////////////////
// Creates ONE folder with permission 0700 (only the server user).
// An existing directory also counts as success.
bool ensureDir(const std::string &path)
{
   if (mkdir(path.c_str(), 0700) == 0)
   {
      return true;
   }
   if (errno == EEXIST)
   {
      struct stat info{};
      if (stat(path.c_str(), &info) == 0)
      {
         if (S_ISDIR(info.st_mode))
         {
            return true;
         }
         errno = ENOTDIR;
      }
   }
   perror(("mkdir failed: " + path).c_str());
   return false;
}

///////////////////////////////////////////////////////////////
// Write a complete file before the caller makes it visible at its final path.
bool writeTemporaryFile(std::string &temporaryPath, const std::string &content)
{
   const int fd = mkstemp(&temporaryPath[0]);
   if (fd == -1)
   {
      perror(("create temporary file failed: " + temporaryPath).c_str());
      return false;
   }

   FILE *out = fdopen(fd, "wb");
   if (out == nullptr)
   {
      perror(("open temporary file failed: " + temporaryPath).c_str());
      close(fd);
      unlink(temporaryPath.c_str());
      return false;
   }
   const bool written = fwrite(content.data(), 1, content.size(), out) == content.size();
   const bool closed = fclose(out) == 0;
   if (!written || !closed)
   {
      fprintf(stderr, "Could not write complete file %s\n", temporaryPath.c_str());
      unlink(temporaryPath.c_str());
      return false;
   }
   return true;
}

// Saves a mail as a new numbered file (1, 2, 3, ...) in the given folder.
bool saveMail(const std::string &folder, const std::string &content)
{
   // Keep incomplete writes out of LIST and READ.
   std::string temporaryPath = folder + "/.mail-XXXXXX";
   if (!writeTemporaryFile(temporaryPath, content))
   {
      return false;
   }

   // Publish at the first free number without replacing any existing mail.
   bool saved = false;
   for (std::size_t number = 1; number <= INT_MAX; ++number)
   {
      const std::string filePath = folder + "/" + std::to_string(number);
      if (link(temporaryPath.c_str(), filePath.c_str()) == 0)
      {
         saved = true;
         break;
      }
      if (errno != EEXIST)
      {
         perror(("publish mail file failed: " + filePath).c_str());
         break;
      }
      if (number == INT_MAX)
      {
         fprintf(stderr, "No free mail number in %s\n", folder.c_str());
      }
   }
   if (unlink(temporaryPath.c_str()) == -1)
   {
      perror(("remove temporary mail file failed: " + temporaryPath).c_str());
   }
   return saved;
}

// On disk, one line per IP contains the absolute expiry in Unix seconds.
bool loadBlacklist()
{
   const std::string path = spoolDir + blacklistFileName;
   errno = 0;
   std::ifstream input(path);
   if (!input.is_open())
   {
      if (errno == ENOENT)
      {
         return true;
      }
      fprintf(stderr, "Cannot open the login blacklist: %s\n", path.c_str());
      return false;
   }

   const std::time_t now = std::time(nullptr);
   std::string line;
   while (std::getline(input, line))
   {
      std::istringstream entry(line);
      std::string ip, extra;
      std::time_t expires = 0;
      in_addr address{};
      if (!(entry >> ip >> expires) || (entry >> extra) || expires <= 0 ||
          inet_pton(AF_INET, ip.c_str(), &address) != 1)
      {
         fprintf(stderr, "Invalid entry in the login blacklist: %s\n", path.c_str());
         return false;
      }
      if (expires > now)
      {
         blacklistedIps[ip] = expires;
      }
   }
   if (input.bad() || !input.eof())
   {
      fprintf(stderr, "Could not read the login blacklist: %s\n", path.c_str());
      return false;
   }
   return true;
}

// Called with loginStateMutex held so simultaneous bans cannot overwrite each other.
bool saveBlacklist(std::time_t now)
{
   std::ostringstream content;
   for (const auto &entry : blacklistedIps)
   {
      if (entry.second > now)
      {
         content << entry.first << ' ' << entry.second << '\n';
      }
   }
   std::string temporaryPath = spoolDir + "/.blacklist-XXXXXX";
   if (!writeTemporaryFile(temporaryPath, content.str()))
   {
      return false;
   }
   const std::string path = spoolDir + blacklistFileName;
   if (rename(temporaryPath.c_str(), path.c_str()) == -1)
   {
      perror("Could not replace the login blacklist");
      unlink(temporaryPath.c_str());
      return false;
   }
   return true;
}

bool authenticateClient(const std::string &clientIp, const std::string &username,
                        const std::string &password)
{
   if (!isValidUsername(username))
   {
      return false;
   }

   // Serialize logins from the same IP, including their LDAP call.
   const std::size_t slot = std::hash<std::string>{}(clientIp) % loginIpMutexes.size();
   std::lock_guard<std::mutex> ipLock(loginIpMutexes[slot]);
   {
      std::lock_guard<std::mutex> stateLock(loginStateMutex);
      const auto blocked = blacklistedIps.find(clientIp);
      if (blocked != blacklistedIps.end())
      {
         if (blocked->second > std::time(nullptr))
         {
            return false;
         }
         blacklistedIps.erase(blocked);
      }
   }

   // An empty password is rejected locally, since LDAP permits anonymous binds.
   const LoginResult result = password.empty() ? LoginResult::rejected : ldapLogin(username, password);
   if (result == LoginResult::unavailable)
   {
      return false;
   }

   const auto key = std::make_pair(username, clientIp);
   std::lock_guard<std::mutex> stateLock(loginStateMutex);
   if (result == LoginResult::accepted)
   {
      loginFailures.erase(key);
      return true;
   }
   if (++loginFailures[key] >= maxLoginFailures)
   {
      loginFailures.erase(key);
      const std::time_t now = std::time(nullptr);
      blacklistedIps[clientIp] = now + blacklistSeconds;
      if (!saveBlacklist(now))
      {
         fprintf(stderr, "Login for %s is blocked, but this ban could not be saved\n", clientIp.c_str());
      }
   }
   return false;
}

///////////////////////////////////////////////////////////////
// Returns the mail file numbers in a folder, sorted: {1, 2, 3, ...}.
// Returns an empty list if the folder does not exist (user has no mails).
std::vector<int> getMailNumbers(const std::string &folder)
{
   std::vector<int> nums;
   DIR *dirp = opendir(folder.c_str());
   if (dirp == NULL)
   {
      return nums;
   }

   struct dirent *direntp;
   while ((direntp = readdir(dirp)) != NULL)
   {
      std::string name = direntp->d_name;
      if (name == "." || name == "..")
      {
         continue;
      }
      try
      {
         nums.push_back(std::stoi(name));
      }
      catch (const std::exception &)
      {
         // skip entries that are not numbers
      }
   }
   closedir(dirp);

   // readdir returns any order -> sort as numbers (1, 2, 10 instead of "1", "10", "2")
   std::sort(nums.begin(), nums.end());
   return nums;
}

///////////////////////////////////////////////////////////////
// Finds the file of message number N in the user's inbox.
// N = position in LIST (1 = first mail), not the file name.
// Returns false if username or number is invalid or the mail does not exist.
bool getMailPath(const std::string &username, const std::string &numberText, std::string &filePath)
{
   if (!isValidUsername(username) || !isValidNumber(numberText))
   {
      return false;
   }

   int msgNumber = std::stoi(numberText); // safe: only digits, max. 9
   std::string inbox = spoolDir + "/" + username + "/inbox";
   std::vector<int> nums = getMailNumbers(inbox);

   if (msgNumber < 1 || msgNumber > (int)nums.size())
   {
      return false;
   }

   // message numbers start at 1, vector positions start at 0
   filePath = inbox + "/" + std::to_string(nums[msgNumber - 1]);
   return true;
}

///////////////////////////////////////////////////////////////
// LOGIN: <username> <password>  ->  OK / ERR
void handleLogin(int sock, const std::string &clientIp, std::string &loggedInUser)
{
   // read both lines first, so the protocol stays in sync even on error
   std::string username, password;
   if (!readline(sock, username))
   {
      return;
   }
   if (!readline(sock, password))
   {
      return;
   }

   loggedInUser.clear();
   if (authenticateClient(clientIp, username, password))
   {
      loggedInUser = username; // remember who this client is (session)
      printf("LOGIN ok: '%s'\n", username.c_str());
      sendAnswer(sock, "OK\n");
   }
   else
   {
      printf("LOGIN failed: '%s'\n", username.c_str());
      sendAnswer(sock, "ERR\n");
   }
}

///////////////////////////////////////////////////////////////
// The subject limit counts UTF-8 code points, not bytes.
bool isValidSubject(const std::string &subject)
{
   std::size_t characters = 0;
   for (std::size_t offset = 0; offset < subject.size();)
   {
      const auto first = static_cast<unsigned char>(subject[offset]);
      std::size_t bytes;
      if (first > 0 && first <= 0x7f)
      {
         bytes = 1;
      }
      else if (first >= 0xc2 && first <= 0xdf)
      {
         bytes = 2;
      }
      else if (first >= 0xe0 && first <= 0xef)
      {
         bytes = 3;
      }
      else if (first >= 0xf0 && first <= 0xf4)
      {
         bytes = 4;
      }
      else
      {
         return false;
      }
      if (bytes > subject.size() - offset || ++characters > 80)
      {
         return false;
      }
      for (std::size_t index = 1; index < bytes; ++index)
      {
         const auto next = static_cast<unsigned char>(subject[offset + index]);
         if ((next & 0xc0) != 0x80)
         {
            return false;
         }
      }
      if (bytes >= 3)
      {
         const auto second = static_cast<unsigned char>(subject[offset + 1]);
         // Exclude overlong sequences, surrogates and values above U+10FFFF.
         if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
             (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
         {
            return false;
         }
      }
      offset += bytes;
   }
   return true;
}

///////////////////////////////////////////////////////////////
// This lock covers the disk update. Reading commands and replying happen outside it.
bool deliverMail(const std::string &sender, const std::string &receiver, const std::string &mailContent)
{
   const std::string receiverDir = spoolDir + "/" + receiver;
   const std::string receiverInbox = receiverDir + "/inbox";
   const std::string senderDir = spoolDir + "/" + sender;
   const std::string senderSent = senderDir + "/sent";

   std::lock_guard<std::mutex> storageLock(mailStoreMutex);
   if (!ensureDir(receiverDir) || !ensureDir(receiverInbox) || !saveMail(receiverInbox, mailContent))
   {
      return false;
   }
   if (!ensureDir(senderDir) || !ensureDir(senderSent) || !saveMail(senderSent, mailContent))
   {
      fprintf(stderr, "Mail delivered to '%s', but the sent copy for '%s' could not be saved\n",
              receiver.c_str(), sender.c_str());
   }
   return true;
}

///////////////////////////////////////////////////////////////
// SEND: <receiver> <subject> <body lines> "."  (sender = logged-in user)
void handleSend(int sock, const std::string &sender)
{
   // ----- 1. read the whole mail until the line "." -----
   // (always read everything first, otherwise leftover lines
   //  would be treated as commands)
   std::string receiver, subject;
   if (!readline(sock, receiver))
   {
      return;
   }
   if (!readline(sock, subject))
   {
      return;
   }

   std::string body;
   std::string line;
   while (true)
   {
      if (!readline(sock, line))
      {
         return; // client gone in the middle -> nothing is saved
      }
      if (line == ".")
      {
         break;
      }
      body += line + "\n";
   }

   // ----- 2. validate (never trust the client) -----
   if (!isValidUsername(sender) || !isValidUsername(receiver) || !isValidSubject(subject))
   {
      printf("SEND rejected: sender='%s' receiver='%s' subject bytes=%zu\n",
             sender.c_str(), receiver.c_str(), subject.size());
      sendAnswer(sock, "ERR\n");
      return;
   }

   // File content = same order as the protocol, so READ can send it back as is.
   const std::string mailContent = sender + "\n" + receiver + "\n" + subject + "\n" + body;
   if (!deliverMail(sender, receiver, mailContent))
   {
      sendAnswer(sock, "ERR\n");
      return;
   }

   // no body in the log: mail content is private
   printf("SEND ok: '%s' -> '%s'\n", sender.c_str(), receiver.c_str());
   sendAnswer(sock, "OK\n");
}

///////////////////////////////////////////////////////////////
// LIST  ->  <count> + one subject per line (inbox of the logged-in user)
void handleList(int sock, const std::string &username)
{
   // invalid name -> no mails (spec: 0 if user unknown)
   if (!isValidUsername(username))
   {
      sendAnswer(sock, "0\n");
      return;
   }

   std::vector<std::string> subjects;
   {
      std::lock_guard<std::mutex> storageLock(mailStoreMutex);
      const std::string inbox = spoolDir + "/" + username + "/inbox";
      for (int num : getMailNumbers(inbox))
      {
         std::ifstream file(inbox + "/" + std::to_string(num));
         if (!file)
         {
            continue;
         }

         std::string line;
         std::getline(file, line);     // line 1: sender
         std::getline(file, line);     // line 2: receiver
         if (std::getline(file, line)) // line 3: subject
         {
            subjects.push_back(line);
         }
      }
   }

   // The count and the subjects come from the same snapshot.
   std::string answer = std::to_string(subjects.size()) + "\n";
   for (const std::string &subject : subjects)
   {
      answer += subject + "\n";
   }
   sendAnswer(sock, answer);
}

///////////////////////////////////////////////////////////////
// READ: <message-number>  ->  OK + whole mail + "." / ERR
void handleRead(int sock, const std::string &username)
{
   // read the number line first, so the protocol stays in sync even on error
   std::string numberText;
   if (!readline(sock, numberText))
   {
      return;
   }

   std::ifstream file;
   {
      std::lock_guard<std::mutex> storageLock(mailStoreMutex);
      std::string filePath;
      if (getMailPath(username, numberText, filePath))
      {
         file.open(filePath);
      }
   }
   if (!file.is_open())
   {
      sendAnswer(sock, "ERR\n");
      return;
   }

   std::string answer = "OK\n";
   std::string line;
   while (std::getline(file, line))
   {
      answer += line + "\n";
   }
   if (file.bad())
   {
      sendAnswer(sock, "ERR\n");
      return;
   }
   // protocol adaptation: "." marks the end, so the client knows the mail is complete
   answer += ".\n";
   sendAnswer(sock, answer);
}

///////////////////////////////////////////////////////////////
// DEL: <message-number>  ->  OK / ERR
// Deletes only the receiver's inbox copy; the sender's sent copy stays.
void handleDel(int sock, const std::string &username)
{
   // read the number line first, so the protocol stays in sync even on error
   std::string numberText;
   if (!readline(sock, numberText))
   {
      return;
   }

   bool deleted = false;
   {
      std::lock_guard<std::mutex> storageLock(mailStoreMutex);
      std::string filePath;
      if (getMailPath(username, numberText, filePath))
      {
         deleted = unlink(filePath.c_str()) == 0;
         if (!deleted)
         {
            perror(("delete failed: " + filePath).c_str());
         }
      }
   }
   sendAnswer(sock, deleted ? "OK\n" : "ERR\n");
}

///////////////////////////////////////////////////////////////
void clientCommunication(int sock, const std::string &clientIp)
{
   std::string line;
   std::string loggedInUser; // Each client thread has its own session.

   while (readline(sock, line))
   {
      if (line == "QUIT")
      {
         return;
      }
      else if (line == "LOGIN")
      {
         handleLogin(sock, clientIp, loggedInUser);
      }
      else if (loggedInUser.empty())
      {
         // everything except LOGIN and QUIT needs a login first
         printf("Command '%s' rejected: not logged in\n", line.c_str());
         sendAnswer(sock, "ERR\n");
      }
      else if (line == "SEND")
      {
         handleSend(sock, loggedInUser);
      }
      else if (line == "LIST")
      {
         handleList(sock, loggedInUser);
      }
      else if (line == "READ")
      {
         handleRead(sock, loggedInUser);
      }
      else if (line == "DEL")
      {
         handleDel(sock, loggedInUser);
      }
      else
      {
         printf("Unknown command: %s\n", line.c_str());
         sendAnswer(sock, "ERR\n");
      }
   }
}
