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
#include <climits>
#include <ldap.h> // LDAP login against the FH directory

#include "../common/network.h"

////////////////////////////////////////////////
/*Global variables to handle the socket and the abort signal*/
////////////////////////////////////////////////
int abortRequested = 0;
int create_socket = -1;
int new_socket = -1;
std::string spoolDir;

////////////////////////////////////////////////
void *clientCommunication(void *data);
void signalHandler(int sig);

// helpers
bool readline(int sock, std::string &line);
void sendAnswer(int sock, const std::string &text);
bool isValidUsername(const std::string &name);
bool isValidNumber(const std::string &text);
bool ensureDir(const std::string &path);
bool saveMail(const std::string &folder, const std::string &content);
std::vector<int> getMailNumbers(const std::string &folder);
bool getMailPath(const std::string &username, const std::string &numberText, std::string &filePath);
bool ldapLogin(const std::string &username, const std::string &password);


// command handlers
void handleSend(int sock, const std::string &sender);
void handleList(int sock, const std::string &username);
void handleRead(int sock, const std::string &username);
void handleDel(int sock, const std::string &username);
void handleLogin(int sock, std::string &loggedInUser);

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

   socklen_t addrlen;
   struct sockaddr_in address, cliaddress;
   int reuseValue = 1;

   ////////////////////////////////////////////////////////////////////////////
   // SIGNAL HANDLER
   // SIGINT (Interrup: ctrl+c)
   // https://man7.org/linux/man-pages/man2/signal.2.html

   if (signal(SIGINT, signalHandler) == SIG_ERR)
   {
      perror("signal can not be registered");
      return EXIT_FAILURE;
   }

   ////////////////////////////////////////////////////////////////////////////
   // CREATE A SOCKET
   // https://man7.org/linux/man-pages/man2/socket.2.html
   // https://man7.org/linux/man-pages/man7/ip.7.html
   // https://man7.org/linux/man-pages/man7/tcp.7.html
   // IPv4, TCP (connection oriented), IP (same as client)
   if ((create_socket = socket(AF_INET, SOCK_STREAM, 0)) == -1)
   {
      perror("Socket error"); // errno set by socket()
      return EXIT_FAILURE;
   }

   ////////////////////////////////////////////////////////////////////////////
   // SET SOCKET OPTIONS
   // https://man7.org/linux/man-pages/man2/setsockopt.2.html
   // https://man7.org/linux/man-pages/man7/socket.7.html
   // socket, level, optname, optvalue, optlen
   if (setsockopt(create_socket,
                  SOL_SOCKET,
                  SO_REUSEADDR,
                  &reuseValue,
                  sizeof(reuseValue)) == -1)
   {
      perror("set socket options - reuseAddr");
      return EXIT_FAILURE;
   }

   if (setsockopt(create_socket,
                  SOL_SOCKET,
                  SO_REUSEPORT,
                  &reuseValue,
                  sizeof(reuseValue)) == -1)
   {
      perror("set socket options - reusePort");
      return EXIT_FAILURE;
   }

   ////////////////////////////////////////////////////////////////////////////
   // INIT ADDRESS
   // Attention: network byte order => big endian
   memset(&address, 0, sizeof(address));
   address.sin_family = AF_INET;
   address.sin_addr.s_addr = INADDR_ANY;
   address.sin_port = htons(port);

   ////////////////////////////////////////////////////////////////////////////
   // ASSIGN AN ADDRESS WITH PORT TO SOCKET
   if (bind(create_socket, (struct sockaddr *)&address, sizeof(address)) == -1)
   {
      perror("bind error");
      return EXIT_FAILURE;
   }
   ///////////////////////////////////////////////////////////////////////////
   // ALLOW CONNECTION ESTABLISHING
   // Socket, Backlog (= count of waiting connections allowed)
   if (listen(create_socket, 5) == -1)
   {
      perror("listen error");
      return EXIT_FAILURE;
   }

   while (!abortRequested)
   {
      /////////////////////////////////////////////////////////////////////////
      // ignore errors here... because only information message
      // https://linux.die.net/man/3/printf
      printf("Waiting for connections...\n");

      /////////////////////////////////////////////////////////////////////////
      // ACCEPTS CONNECTION SETUP
      // blocking, might have an accept-error on ctrl+c
      addrlen = sizeof(struct sockaddr_in);
      if ((new_socket = accept(create_socket,
                               (struct sockaddr *)&cliaddress,
                               &addrlen)) == -1)
      {
         if (abortRequested)
         {
            perror("accept error after aborted");
         }
         else
         {
            perror("accept error");
         }
         break;
      }

      /////////////////////////////////////////////////////////////////////////
      // START CLIENT
      // ignore printf error handling
      printf("Client connected from %s:%d...\n",
             inet_ntoa(cliaddress.sin_addr),
             ntohs(cliaddress.sin_port));
      clientCommunication(&new_socket); // returnValue can be ignored
      new_socket = -1;
   }

   // frees the descriptor
   if (create_socket != -1)
   {
      if (shutdown(create_socket, SHUT_RDWR) == -1)
      {
         perror("shutdown create_socket");
      }
      if (close(create_socket) == -1)
      {
         perror("close create_socket");
      }
      create_socket = -1;
   }

   return EXIT_SUCCESS;
}
/////////////////////////////////////////////////////////
bool readline(int sock, std::string &line)
{
   line.clear();
   while (true)
   {
      char c;
      ssize_t n = recv(sock, &c, 1, 0);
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
bool ldapLogin(const std::string &username, const std::string &password)
{
   // never trust the client:
   // - only a-z0-9, max 8 -> no strange characters in the DN (LDAP injection)
   // - empty password = "anonymous bind" -> LDAP would answer SUCCESS!
   if (!isValidUsername(username) || password.empty())
   {
      return false;
   }

   // 1. create the LDAP handle (no network traffic yet)
   LDAP *ldapHandle = NULL;
   if (ldap_initialize(&ldapHandle, "ldap://ldap.technikum-wien.at:389") != LDAP_SUCCESS)
   {
      fprintf(stderr, "ldap_initialize failed\n");
      return false;
   }

   // 2. LDAP version 3 + switch the connection to TLS (password encrypted on the way)
   int version = LDAP_VERSION3;
   if (ldap_set_option(ldapHandle, LDAP_OPT_PROTOCOL_VERSION, &version) != LDAP_OPT_SUCCESS ||
       ldap_start_tls_s(ldapHandle, NULL, NULL) != LDAP_SUCCESS)
   {
      fprintf(stderr, "LDAP setup / TLS failed\n");
      ldap_unbind_ext_s(ldapHandle, NULL, NULL);
      return false;
   }

   // 3. bind = log in as this user. Success = password is correct.
   std::string bindDn = "uid=" + username + ",ou=people,dc=technikum-wien,dc=at";
   BerValue cred;
   cred.bv_val = (char *)password.c_str();
   cred.bv_len = password.size();

   int rc = ldap_sasl_bind_s(ldapHandle, bindDn.c_str(), LDAP_SASL_SIMPLE, &cred, NULL, NULL, NULL);

   // 4. always close the connection (also on wrong password)
   ldap_unbind_ext_s(ldapHandle, NULL, NULL);

   if (rc != LDAP_SUCCESS)
   {
      fprintf(stderr, "LDAP bind for '%s' failed: %s\n", username.c_str(), ldap_err2string(rc));
      return false;
   }
   return true;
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
// Saves a mail as a new numbered file (1, 2, 3, ...) in the given folder.
bool saveMail(const std::string &folder, const std::string &content)
{
   // Keep incomplete writes out of LIST and READ.
   std::string temporaryPath = folder + "/.mail-XXXXXX";
   const int fd = mkstemp(&temporaryPath[0]);
   if (fd == -1)
   {
      perror(("create mail file failed: " + folder).c_str());
      return false;
   }

   FILE *out = fdopen(fd, "wb");
   if (out == nullptr)
   {
      perror(("open mail file failed: " + temporaryPath).c_str());
      close(fd);
      unlink(temporaryPath.c_str());
      return false;
   }
   const bool written = fwrite(content.data(), 1, content.size(), out) == content.size();
   const bool closed = fclose(out) == 0;
   if (!written || !closed)
   {
      fprintf(stderr, "Could not write complete mail in %s\n", folder.c_str());
      unlink(temporaryPath.c_str());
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
void handleLogin(int sock, std::string &loggedInUser)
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

   if (ldapLogin(username, password))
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

   // ----- 3. create folders (mkdir creates one level -> parent first) -----
   std::string receiverDir = spoolDir + "/" + receiver;
   std::string receiverInbox = receiverDir + "/inbox";
   std::string senderDir = spoolDir + "/" + sender;
   std::string senderSent = senderDir + "/sent";

   if (!ensureDir(spoolDir) ||
       !ensureDir(receiverDir) || !ensureDir(receiverInbox))
   {
      sendAnswer(sock, "ERR\n");
      return;
   }

   // ----- 4. save to the receiver's inbox, then try the optional sent copy -----
   // file content = same order as the protocol, so READ can send it back as is
   std::string mailContent = sender + "\n" + receiver + "\n" + subject + "\n" + body;

   if (!saveMail(receiverInbox, mailContent))
   {
      sendAnswer(sock, "ERR\n");
      return;
   }
   if (!ensureDir(senderDir) || !ensureDir(senderSent) || !saveMail(senderSent, mailContent))
   {
      fprintf(stderr, "Mail delivered to '%s', but the sent copy for '%s' could not be saved\n",
              receiver.c_str(), sender.c_str());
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

   std::string inbox = spoolDir + "/" + username + "/inbox";
   std::vector<int> nums = getMailNumbers(inbox);

   // collect subjects first, count afterwards -> count always matches the lines
   std::vector<std::string> subjects;
   for (int num : nums)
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

   std::string filePath;
   if (!getMailPath(username, numberText, filePath))
   {
      sendAnswer(sock, "ERR\n");
      return;
   }

   std::ifstream file(filePath);
   if (!file)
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

   std::string filePath;
   if (!getMailPath(username, numberText, filePath))
   {
      sendAnswer(sock, "ERR\n");
      return;
   }

   // unlink = delete a file (system call, see man 2 unlink)
   if (unlink(filePath.c_str()) == -1)
   {
      perror(("delete failed: " + filePath).c_str());
      sendAnswer(sock, "ERR\n");
      return;
   }

   sendAnswer(sock, "OK\n");
}

///////////////////////////////////////////////////////////////
void *clientCommunication(void *data)
{
   int *current_socket = (int *)data;
   std::string line;
   std::string loggedInUser; // empty = not logged in yet (one per client, NOT global -> threads later)

   do
   {
      /////////////////////////////////////////////////////////////////////////
      // RECEIVE
      if (!readline(*current_socket, line))
      {
         printf("client closed remote socket\n");
         break;
      }
      if (line == "QUIT")
      {
         break;
      }
      else if (line == "LOGIN")
      {
         handleLogin(*current_socket, loggedInUser);
      }
      else if (loggedInUser.empty())
      {
         // everything except LOGIN and QUIT needs a login first
         printf("Command '%s' rejected: not logged in\n", line.c_str());
         sendAnswer(*current_socket, "ERR\n");
      }
      else if (line == "SEND")
      {
         handleSend(*current_socket, loggedInUser);
      }
      else if (line == "LIST")
      {
         handleList(*current_socket, loggedInUser);
      }
      else if (line == "READ")
      {
         handleRead(*current_socket, loggedInUser);
      }
      else if (line == "DEL")
      {
         handleDel(*current_socket, loggedInUser);
      }
      else
      {
         printf("Unknown command: %s\n", line.c_str());
         sendAnswer(*current_socket, "ERR\n");
      }
      
   } while (!abortRequested);

   // closes/frees the descriptor if not already
   if (*current_socket != -1)
   {
      if (shutdown(*current_socket, SHUT_RDWR) == -1)
      {
         perror("shutdown new_socket");
      }
      if (close(*current_socket) == -1)
      {
         perror("close new_socket");
      }
      *current_socket = -1;
   }

   return NULL;
}
///////////////////////////////////
void signalHandler(int sig)
{
   if (sig == SIGINT)
   {
      printf("abort Requested... "); // ignore error
      abortRequested = 1;
      /////////////////////////////////////////////////////////////////////////
      // With shutdown() one can initiate normal TCP close sequence ignoring
      // the reference count.
      // https://beej.us/guide/bgnet/html/#close-and-shutdownget-outta-my-face
      // https://linux.die.net/man/3/shutdown
      if (new_socket != -1)
      {
         if (shutdown(new_socket, SHUT_RDWR) == -1)
         {
            perror("shutdown new_socket");
         }
         if (close(new_socket) == -1)
         {
            perror("close new_socket");
         }
         new_socket = -1;
      }

      if (create_socket != -1)
      {
         if (shutdown(create_socket, SHUT_RDWR) == -1)
         {
            perror("shutdown create_socket");
         }
         if (close(create_socket) == -1)
         {
            perror("close create_socket");
         }
         create_socket = -1;
      }
   }
   else
   {
      exit(sig);
   }
}
