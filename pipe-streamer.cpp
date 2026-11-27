// SPDX-License-Identifier: GPL-3.0-or-later

/* Pipe-Streamer - Stream stdin to connected HTTP clients, with zero latency
 * Copyright (C) 2026 - Julien ROBIN
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>. */


#include <arpa/inet.h> // For accessing the Linux implementation of network sockets
// At time of writing this this also includes <sys/socket.h> and <netinet/in.h>.

#include <asm/termbits.h> // Definition of constants for ioctl() calls
#include <sys/ioctl.h>    // For accessing the Linux implementation of of ioctl()
#include <unistd.h>       // For accessing the Linux implementation of close() and write() functions at least
#include <fcntl.h>        // For accessing the Linux implementation of fcntl() to manipulate file descriptor
#include <errno.h>        // For accessing the Linux implementation of errno to get number of last error

#include <condition_variable>  // For accessing the std c++ implementation of std::condition_variable and associated wait() function
#include <iostream> // For accessing the std c++ implementation of cout, cerr, cin, and endl at least
#include <iomanip>  // Setting double printing format
#include <cstring>  // For accessing the std c++ implementation of memset() at least
#include <cstdlib>  // For accessing the std c++ implementation of atoi() at least
#include <cstdint>  // For accessing the std c++ implementation of integer types like uint16_t
#include <chrono>   // For time measurement
#include <thread>   // For accessing the std c++ threads implementation - See https://stackoverflow.com/questions/266168/simple-example-of-threading-in-c
#include <future>   // For accessing std::promise and std::future for a non-blocking way to check whether threads are terminated
#include <vector>   // https://en.cppreference.com/w/cpp/container/vector.html
#include <mutex>    // https://en.cppreference.com/w/cpp/thread/mutex.html
#include <list>     // https://en.cppreference.com/w/cpp/container/list.html

#define HTTP_200_RESPONSE "HTTP/1.0 200 OK\r\nContent-type: application/octet-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n"
#define HTTP_401_RESPONSE "HTTP/1.0 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"Pipe-Streamer basic HTTP authentication\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
#define HTTP_405_RESPONSE "HTTP/1.0 405 Method Not Allowed\r\nAllow: GET\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
#define HTTP_431_RESPONSE "HTTP/1.0 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
#define HTTP_CLIENT_AUTH_HEADER "Authorization: Basic "

#define DEFAULT_PORT_NUMBER 8080
#define INPUT_BUFFER_SIZE 8192 // Used for cin.read() and socket recv()
#define MAX_REQUEST_SIZE 16384 // 16 KiB (as generally, few hundreds bytes is enough for an HTTP GET request, I believe 16 KiB is more than large enough)
#define MAX_CLIENT_COUNT 16    // Each client causes resources and buffers allocation (and shared bandwidth usage). Adjust to fit your needs and resources.
#define MAX_SEND_QUEUE 2621440 // 2.5 MiB

#define PERIODIC_STDIN_STATS 1      // Set to 1 to enable "cerr" printing of periodic stdin data input statistics.
#define PERIODIC_STDIN_STATS_MIN 10 // Minimal number of minutes separating printing of periodic stdin data input statistics if enabled.
#define STDIN_ITERATIONS_STATS 1024 // Defines the number of stdin read operations that are required for stdin data input statistics.

const char* port_parameter_small = "-p";
const char* port_parameter_extended = "--port=";

const char* auth_parameter_small = "-a";
const char* auth_parameter_extended = "--auth=";

using namespace std; // To avoid the need of manually adding std:: in front of too many things, using it by default.
using namespace std::chrono_literals;

using std::chrono::seconds;
using std::chrono::milliseconds;
using std::chrono::microseconds;
using std::chrono::duration_cast;

// Memo: if needed, run pipe-streamer with an active stdin using following command:
// ncat -l -p 8081 | ./pipe-streamer

// These will be accessed from several threads and functions:
list<int> clients_fd_list;
list<int> granted_clients_fd_list;
mutex clients_fd_lists_mutex;


struct thread_and_state
{
    thread *thread_ptr;
    std::future<void> *future_finished_signal;
};

struct thread_list_struct
{
    std::condition_variable cleaning_thread_wake_up;
    list<thread_and_state*> thread_list;
    mutex list_mutex;

    bool application_exiting = false;
};

// TODO: make above #define values user replaceable in the future
// TODO: add kill signals handlers
// TODO: cin.read(), possible to read less than INPUT_BUFFER_SIZE?
// TODO: cerr mutex? On closure all clients closure messages are scrambled together...
// TODO: Test performance of std:mutex (had issue few years ago, threads waiting on "lock" weren't immediately waking up on another thread's unlock
// TODO: cerr, should we put "dots" at the end of sentences? Yes or No, but do the same everywhere

void cstr_to_vector (const char* input_str, vector<uint8_t>& output_vector)
{
    size_t i=0;
    output_vector.clear();

    while (true) {
        if (input_str[i] == 0x00) // When reaching the end of the null terminated string
            return;
        else {
            output_vector.push_back(input_str[i]);
            i++;
        }
    }
}

bool compare_ends (const vector<uint8_t>& compared_data, const vector<uint8_t>& expected_end)
{
    // Easier reading:
    size_t expected_end_size = expected_end.size();
    size_t compared_data_size = compared_data.size();

    if (compared_data_size < expected_end_size)
        return false; // Compared data is too short to contain the expected end.

    bool difference = false; // Will go true if a difference is found below

    for (size_t i=0; i<expected_end_size; i++) {
        if (compared_data[compared_data_size - 1 - i] != expected_end[expected_end_size - 1 - i]) {
            difference = true;
        }
    }

    if (difference == true)
        return false; // A difference has been found, comparison failure.
    else
        return true; // No difference found, comparison succeeded.
}

bool compare_ends (const char *compared_data, const char* expected_end)
{
    vector<uint8_t> compared_data_vector;
    vector<uint8_t> expected_end_vector;

    cstr_to_vector(compared_data, compared_data_vector);
    cstr_to_vector(expected_end, expected_end_vector);

    return compare_ends(compared_data_vector, expected_end_vector);
}

bool compare_starts (const vector<uint8_t>& compared_data, const vector<uint8_t>& expected_start)
{
    // Easier reading:
    size_t expected_start_size = expected_start.size();
    size_t compared_data_size = compared_data.size();

    if (compared_data_size < expected_start_size)
        return false; // Compared data is too short to contain the expected start.

    bool difference = false; // Will go true if a difference is found below

    for (size_t i=0; i<expected_start_size; i++) {
        if (compared_data[i] != expected_start[i]) {
            difference = true;
        }
    }

    if (difference == true)
        return false; // A difference has been found, comparison failure.
    else
        return true; // No difference found, comparison succeeded.
}

bool compare_starts (const char *compared_data, const char* expected_start)
{
    vector<uint8_t> compared_data_vector;
    vector<uint8_t> expected_start_vector;

    cstr_to_vector(compared_data, compared_data_vector);
    cstr_to_vector(expected_start, expected_start_vector);

    return compare_starts(compared_data_vector, expected_start_vector);
}

bool compare_strings (const vector<uint8_t>& compared_data, const vector<uint8_t>& expected_data)
{
    // Easier reading:
    size_t expected_data_size = expected_data.size();
    size_t compared_data_size = compared_data.size();

    if (compared_data_size != expected_data_size)
        return false; // Size differs.

    bool difference = false; // Will go true if a difference is found below

    for (size_t i=0; i<expected_data_size; i++) {
        if (compared_data[i] != expected_data[i]) {
            difference = true;
        }
    }

    if (difference == true)
        return false; // A difference has been found, comparison failure.
    else
        return true; // No difference found, comparison succeeded.
}

bool compare_strings (const char *compared_data, const char* expected_data)
{
    vector<uint8_t> compared_data_vector;
    vector<uint8_t> expected_data_vector;

    cstr_to_vector(compared_data, compared_data_vector);
    cstr_to_vector(expected_data, expected_data_vector);

    return compare_strings(compared_data_vector, expected_data_vector);
}

bool check_client_request (vector<uint8_t>& client_request, vector<uint8_t>& expected_authorization_string)
{
    bool client_authorization_code_found = false;
    size_t client_authorization_code_position = 0;

    // Looking for potential(s) begining(s) of the client's authorization header
    for (size_t i=0; i<client_request.size(); i++) {
        // We at least need the 1st letter to match
        if (client_request[i] == HTTP_CLIENT_AUTH_HEADER[0]) {
            // Before going any further: ensure the client_request remaing size is sufficient to contain HTTP_CLIENT_AUTH_HEADER
            if ( (client_request.size() - i) < (sizeof HTTP_CLIENT_AUTH_HEADER - 1)) {
                break; // Remaining size is insufficient
            }

            // First letter matches, remaining size is coherent, let's check if this really is the client's authorization header
            bool difference = false; // Will go true if a difference is found below

            // Second for loop for HTTP_CLIENT_AUTH_HEADER comparison
            for (size_t j=0; j < (sizeof HTTP_CLIENT_AUTH_HEADER - 1); j++) {
                if (client_request[i+j] != HTTP_CLIENT_AUTH_HEADER[j]) {
                    difference = true;
                }
            }

            // Now that the second for loop is over:
            if (difference == false) {
                client_authorization_code_found = true;
                client_authorization_code_position = i + sizeof HTTP_CLIENT_AUTH_HEADER - 1;
                break; // Exiting the 1st for loop
            }
        }
    }

    // Client's authorization header search loops are over. Have we found it?
    if (client_authorization_code_found == false)
        return false;

    // Extracting the authorization string
    vector<uint8_t> client_authorization_string;

    for (size_t i=client_authorization_code_position; i < (client_request.size()-1); i++) {

        // Do not include end of the line:
        if ((client_request[i] == '\r') && (client_request[i+1] == '\n')) {
            break;
        }

        // Otherwise:
        client_authorization_string.push_back(client_request[i]);
    }

    // Let's compare authorization strings
    if (client_authorization_string.size() != expected_authorization_string.size()) {
        return false; // Size differs
    }

    for (size_t i=0; i<client_authorization_string.size(); i++) {
        if (client_authorization_string[i] != expected_authorization_string[i]) {
            return false; // Content differs
        }
    }

    // Arriving here means authorization strings are matching
    return true;
}

void client_reading_loop(int client_fd, vector<uint8_t> expected_authorization_string, std::promise<void> thread_finishing_signal, thread_list_struct *recv_thread_list)
{
    // For this initial release, we just wait for the initial client HTTP request to be complete (but we don't really read it).
    // However and even after, keep waiting on recv() function allows to spot client disconnections.
    bool initial_request_complete = false;

    // This will be used to retrieve client originating IP address and port:
    sockaddr_in6 client_ip_port;
    socklen_t client_ip_port_len = sizeof client_ip_port;
    char str_client_addr[64] = { 0 };

    int ret_code = getpeername(client_fd, (sockaddr *)&client_ip_port, &client_ip_port_len);
    if (ret_code != 0) {
        cerr << "Failed to get client originating address and port from client_reading_loop." << endl;
        memset(&client_ip_port, 0, sizeof client_ip_port); // When doing this, client address is shown as "[::]:0"
    }

    // Translating binary address format to text:
    inet_ntop(AF_INET6, &client_ip_port.sin6_addr, str_client_addr, sizeof str_client_addr);

    // And we are good to go:
    cerr << "Handling new connection from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << "." << endl;

    // In order to use nonblocking IO to transmit / send stdin data, ensure socket send buffer is able to queue as much as needed:
    int initial_send_buffer_size = 0;
    int custom_send_buffer_size = MAX_SEND_QUEUE;
    socklen_t answer_var_size = sizeof initial_send_buffer_size;

    int ret_code_get = getsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &initial_send_buffer_size, &answer_var_size);
    int ret_code_set = setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &custom_send_buffer_size, sizeof custom_send_buffer_size);

    if (ret_code_get != -1 && ret_code_set != -1)
        cerr << "Changed socket maximum send queue size from " << initial_send_buffer_size << " bytes to MAX_SEND_QUEUE = " << MAX_SEND_QUEUE << " bytes." << endl;

    else if (ret_code_get == -1 && ret_code_set != -1)
        cerr << "Changed socket maximum send queue size to MAX_SEND_QUEUE = " << MAX_SEND_QUEUE << " bytes." << endl;

    else if (ret_code_get != -1 && ret_code_set == -1)
        cerr << "WARNING: Socket maximum send queue size is " << initial_send_buffer_size << " bytes, failed to change to MAX_SEND_QUEUE = " << MAX_SEND_QUEUE << " bytes!" << endl;

    else
        cerr << "WARNING: Socket maximum send queue size is unknown and cannot be set to " << MAX_SEND_QUEUE << " bytes!" << endl;


    // Do not return without freeing this:
    uint8_t *read_buffer = new uint8_t[INPUT_BUFFER_SIZE];
    vector<uint8_t> merged_request; // In case the request is received in consecutive partial parts

    while (true) {
        // This is going to wait for new data arrival, external client disconnection, or internal "shutdown" on the client file descriptor.
        ssize_t recv_ret = recv(client_fd, read_buffer, INPUT_BUFFER_SIZE, 0);

        if (recv_ret == 0) {
            cerr << "Connection from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " has been gracefully closed." << endl;
            break; // Leaving the while() loop
        } else if (recv_ret < 0) {
            cerr << "Connection from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " has been unexpectedly closed." << endl;
            break; // Leaving the while() loop
        }

        // Reaching this point means data has been received.

        if (initial_request_complete == true) {
            cerr << "Ignoring " << recv_ret << " bytes from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << "." << endl;
            continue; // Go back to the top of the while() loop
        }

        cerr << "Received " << recv_ret << " bytes from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << "." << endl;

        // Checking against MAX_REQUEST_SIZE
        if ((merged_request.size() + recv_ret) > MAX_REQUEST_SIZE) {
            cerr << "Request size from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " is exceeding MAX_REQUEST_SIZE = " << MAX_REQUEST_SIZE << ", sending 431." << endl;

            ssize_t ret_code = send(client_fd, HTTP_431_RESPONSE, sizeof HTTP_431_RESPONSE - 1, 0);

            if (ret_code != sizeof HTTP_431_RESPONSE - 1) {
                cerr << "Failed to transmit HTTP_431_RESPONSE, errno = " << errno << "." << endl;
            }
            break; // Leaving the while() loop
        }

        // Stacking received data into "merged_request"
        for (ssize_t i=0; i<recv_ret; i++)
            merged_request.push_back(read_buffer[i]);

        // Figured out 2 alternatives to spot the end of an initial HTTP request header:
        vector<uint8_t> expected_end_1 = {'\r', '\n', '\r', '\n', '\0'};
        vector<uint8_t> expected_end_2 = {'\r', '\n', '\r', '\n'};

        if ((compare_ends(merged_request, expected_end_1) == false) && (compare_ends(merged_request, expected_end_2) == false)) {
            cerr << "Initial HTTP request from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " is incomplete, will wait for more incoming bytes." << endl;
            continue; // Go back to the top of the while() loop
        }

        // Reaching this point means the end of the initial header has been found.
        vector<uint8_t> expected_method = {'G', 'E', 'T', ' '};
        if (compare_starts(merged_request, expected_method) == false) {
            cerr << "Request from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " isn't a GET request, sending 405." << endl;

            ssize_t ret_code = send(client_fd, HTTP_405_RESPONSE, sizeof HTTP_405_RESPONSE - 1, 0);

            if (ret_code != sizeof HTTP_405_RESPONSE - 1) {
                cerr << "Failed to send HTTP_405_RESPONSE, errno = " << errno << "." << endl;
            }
            break; // Leaving the while() loop
        }

        if (expected_authorization_string.size() > 0) {
            // A basic HTTP authentication is required
            if (check_client_request(merged_request, expected_authorization_string) == false) {
                cerr << "Request from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " didn't provide expected credentials, sending 401." << endl;

                ssize_t ret_code = send(client_fd, HTTP_401_RESPONSE, sizeof HTTP_401_RESPONSE - 1, 0);

                if (ret_code != sizeof HTTP_401_RESPONSE - 1) {
                    cerr << "Failed to send HTTP_401_RESPONSE, errno = " << errno << "." << endl;
                }
                break; // Leaving the while() loop
            }
        }

        // Client initial request is now regarded as complete
        initial_request_complete = true;
        cerr << "Initial HTTP request from [" << str_client_addr << "]:" << ntohs(client_ip_port.sin6_port) << " is complete." << endl;

        // Answering by sending the HTTP 200 answer header:
        ssize_t send_ret = send(client_fd, HTTP_200_RESPONSE, sizeof HTTP_200_RESPONSE - 1, MSG_DONTWAIT);
        if (send_ret == -1) {
            cerr << "Failed to send HTTP_200_RESPONSE, errno = " << errno << ". Closing connection." << endl;
            break; // Leaving the while() loop
        }

        // After following blocks, future stdin incoming data will be transmitted to this client too:
        clients_fd_lists_mutex.lock();
        granted_clients_fd_list.push_back(client_fd);
        clients_fd_lists_mutex.unlock();
    }

    // Loop is over: client is disconnected, or about to be disconnected.

    // Removing disconnecting client from the lists
    clients_fd_lists_mutex.lock();
    clients_fd_list.remove(client_fd);
    granted_clients_fd_list.remove(client_fd);
    clients_fd_lists_mutex.unlock();

    close(client_fd); // Closing disconnecting client

    delete[] read_buffer;

    // Deletion of the current thread resources has to be done from outside of here
    recv_thread_list->list_mutex.lock();
    thread_finishing_signal.set_value();
    recv_thread_list->cleaning_thread_wake_up.notify_all();
    recv_thread_list->list_mutex.unlock();

    // Now it's ok to return
    return;
}

void print_stdin_stats (vector<int64_t>& stdin_wait_times_µs, int64_t statistics_duration_µs, ssize_t total_byte_count)
{
    int64_t max_stdin = 0;

    for (size_t i=0; i < stdin_wait_times_µs.size(); i++) {
        if (stdin_wait_times_µs[i] > max_stdin)
            max_stdin = stdin_wait_times_µs[i];
    }

    double stdin_percent_max[10] = { 0.000 };
    for (int i=0; i<10; i++)
        stdin_percent_max[i] = max_stdin * (0.10 * (1+i));

    size_t percentile_repartition[10] = { 0 };

    int64_t cumulated_wait_time = 0;
    int64_t cumulated_time_in_range[10] = { 0 };

    for (size_t i=0; i < stdin_wait_times_µs.size(); i++) {
        cumulated_wait_time += stdin_wait_times_µs[i];

        for (int j=0; j<10; j++) {
            if (j == 0) {
                if ((stdin_wait_times_µs[i] >= 0) && (stdin_wait_times_µs[i] <= stdin_percent_max[j])) {
                    percentile_repartition[j] += 1;
                    cumulated_time_in_range[j] += stdin_wait_times_µs[i];
                }
            }
            else {
                if ((stdin_wait_times_µs[i] > stdin_percent_max[j-1]) && (stdin_wait_times_µs[i] <= stdin_percent_max[j])) {
                    percentile_repartition[j] += 1;
                    cumulated_time_in_range[j] += stdin_wait_times_µs[i];
                }
            }
        }
    }

    double percentile_repartition_pct[10] = { 0.000 };

    for (int i=0; i<10; i++)
        percentile_repartition_pct[i] = 100.0 * double(percentile_repartition[i]) / double(stdin_wait_times_µs.size());

    double average_bandwidth = total_byte_count * 1000000.0 / statistics_duration_µs; // Bytes per second / Bps

    // Setting floating point numbers printing format:
    cerr << std::fixed << std::setprecision(3);

    cerr << "Periodic statistics summary for " << stdin_wait_times_µs.size() << " past stdin read iterations, ";
    cerr << "over " << (double)(statistics_duration_µs) / (1000*1000) << " seconds" << endl;
    cerr << "Cumulated " << total_byte_count << " received bytes (" << (double)(total_byte_count)/(1024.0*1024.0) << " MB)" << endl;
    cerr << "Maximum stdin read wait time: " << max_stdin << " µs (" << (double)(max_stdin)/(1000) << " ms, " << (double)(max_stdin)/(1000*1000) << " sec)" << endl;
    cerr << "Average bandwidth: " << (8.000 * average_bandwidth / (1000000)) << " Mbps" << endl; // Megabits per second / Mbps

    cerr << "Input read iterations time repartition:" << endl;

    for (int j=0; j<10; j++) {
        if (percentile_repartition[j] != 0) {
            cerr << " - From " << j*10 << "% to " << (j+1)*10 << "% of the maximum read time: ";
            cerr << percentile_repartition_pct[j] << "% of iterations, ";
            cerr << (100.0 * cumulated_time_in_range[j] / cumulated_wait_time) << "% of wait time" << endl;
        }
    }

    cerr << "--------------------------------------------------------------------------------" << endl;
}

// While the application is running, terminated threads resources are released and removed from the list using this function (which itself is called as thread by the way).
// Even if this is done from main() when the application is about to exit, here we avoid cumulating too many allocated things in memory after too many thousands of closed connections.
void cleaning_loop (thread_list_struct *recv_thread_list)
{
    std::unique_lock<std::mutex> mutex_locker(recv_thread_list->list_mutex); // Locked
    while (recv_thread_list->application_exiting == false)
    {
        recv_thread_list->cleaning_thread_wake_up.wait(mutex_locker); // Mutex is unlocked during wait(), locked again after wait

        // Checking this again after the waiting time:
        if (recv_thread_list->application_exiting == true)
            break;

        size_t deleted_threads = 0;

        // Checking threads for pending deletion
        list<thread_and_state*> threads_to_delete;

        for (thread_and_state *current_element : recv_thread_list->thread_list) {
            auto finished_status = current_element->future_finished_signal->wait_for(0ms);

            if (finished_status == std::future_status::ready) {
                threads_to_delete.push_back(current_element); // The associated thread signaled itself as finished.
            }
        }

        while (threads_to_delete.size() > 0)
        {
            thread_and_state *current_element = threads_to_delete.front(); // Retrieve from the list
            threads_to_delete.pop_front(); // Then remove from the list
            recv_thread_list->thread_list.remove(current_element); // Remove from this list too

            current_element->thread_ptr->join(); // Waiting for / ensuring it's actually over...

            // Deleting associated resources
            delete current_element->thread_ptr;
            delete current_element->future_finished_signal;
            delete current_element;

            deleted_threads++;
        }

        if (deleted_threads == 0)
            cerr << "The cleaning loop has been awakened but no resource has been released." << endl;
        else
            cerr << "The cleaning loop has been awakened, resource release count: " << deleted_threads << "." << endl;
    }

    if (mutex_locker.owns_lock() == true)
        mutex_locker.unlock();

    cerr << "Exiting the cleaning loop." << endl;
}

void stdin_relay_loop (int listening_socket_fd)
{
    char* stdin_read_buffer = new char[INPUT_BUFFER_SIZE]; // Do not return without freeing this

    // These are for the statistics:
    vector<int64_t> stdin_wait_times_µs;
    ssize_t cumulated_byte_count = 0;
    std::chrono::time_point statistics_start_time = std::chrono::high_resolution_clock::now();
    std::chrono::time_point last_statistics_print = std::chrono::high_resolution_clock::now() - std::chrono::seconds(61 * PERIODIC_STDIN_STATS_MIN); // Already old enough for a 1st print.
    bool first_stdin_read = true; // This will be used to reset/start the statistics measurement when stdin data actually starts to flow.

    while (true) {
        std::chrono::time_point before_stdin_wait = std::chrono::high_resolution_clock::now();

        // This single line is pipe-streamer's input data source:
        ssize_t read_size = read(STDIN_FILENO, stdin_read_buffer, INPUT_BUFFER_SIZE);

        std::chrono::time_point after_stdin_wait = std::chrono::high_resolution_clock::now();
        int64_t stdin_wait_time_µs = duration_cast<microseconds>(after_stdin_wait - before_stdin_wait).count();
        stdin_wait_times_µs.push_back(stdin_wait_time_µs); // Keeping this wait time for statistics.

        if (read_size == 0) {
            cerr << "Input channel (stdin) seems to be closed. Closing listening socket..." << endl;
            break;
        }
        if (read_size < 0) {
            cerr << "Input channel (stdin) error. Closing listening socket..." << endl;
            break;
        }

        // Reaching this point means actual stdin data has been received.
        // Time to transmit the received stdin data to connected clients.

        // First stdin data arrival means beginning of the statistics measurement:
        if (first_stdin_read == true) {
            first_stdin_read = false; // There can be only one
            stdin_wait_times_µs.clear();
            cumulated_byte_count = 0;
            statistics_start_time = std::chrono::high_resolution_clock::now();
        }

        cumulated_byte_count += read_size;

        clients_fd_lists_mutex.lock(); // We shouldn't forget to unlock it after the for loop
        list<int> pending_client_deletion_list;

        for (int client_fd : granted_clients_fd_list) {
            // This is asking for a nonblocking transmission:
            ssize_t ret_code = send(client_fd, stdin_read_buffer, read_size, MSG_DONTWAIT);

            if (ret_code != -1)
                continue; // No error reported, go to next client_fd

            // When reaching this point: something failed.
            cerr << "Failed to transmit stdin data to a connected client, errno = " << errno << ". Closing it." << endl;

            if (errno != EWOULDBLOCK) {
                // This isn't a well known error, nothing more to add for instance.
                shutdown(client_fd, SHUT_RDWR);
                pending_client_deletion_list.push_back(client_fd);
                continue; // go to next client_fd
            }

            // Reaching this point means errno == EWOULDBLOCK
            // By experience, it happens when the send queue is too full to get the new data added to it.
            // Checking currently queued bytes count:

            int client_queued_bytes = 0;
            ret_code = ioctl(client_fd, TIOCOUTQ, &client_queued_bytes);
            if (ret_code == -1) {
                cerr << "Failed to check send queue for the connected client, errno = " << errno << endl;
                shutdown(client_fd, SHUT_RDWR);
                pending_client_deletion_list.push_back(client_fd);
                continue; // go to next client_fd
            }

            cerr << "Related client send queue already contains " << client_queued_bytes << " outgoing pending bytes, failed to add " << read_size << " more." << endl;
            cerr << "This failure may be caused by connectivity issue like interruption, lag, or insufficient bandwidth available to keep up between client an server." << endl;

            if ((client_queued_bytes + read_size) > MAX_SEND_QUEUE) {
                cerr << "In case your regular [jitter × bandwidth] overcomes MAX_SEND_QUEUE, you may try to rise MAX_SEND_QUEUE. But in case of insufficient bandwidth, this won't be a fix. " << endl;
                cerr << "Also, beware max RAM usage in case many clients are able to connect (each one having the ability to occupy MAX_SEND_QUEUE bytes of RAM on the server)" << endl;
            }

            shutdown(client_fd, SHUT_RDWR);
            pending_client_deletion_list.push_back(client_fd);
            continue; // go to next client_fd
        }

        // This is going to avoid future sending attempts to erroneous clients
        for (int client_fd : pending_client_deletion_list)
            granted_clients_fd_list.remove(client_fd);

        clients_fd_lists_mutex.unlock();

        // Periodic stats printing:
        if (stdin_wait_times_µs.size() >= STDIN_ITERATIONS_STATS) {
            std::chrono::time_point time_now = std::chrono::high_resolution_clock::now();

            // How many time elapsed since last statistics print?
            int64_t seconds_since_last_statistics_print = duration_cast<seconds>(time_now - last_statistics_print).count();
            int64_t periodic_stdin_stats_min_sec_threshold = PERIODIC_STDIN_STATS_MIN * 60;

            if (seconds_since_last_statistics_print >= periodic_stdin_stats_min_sec_threshold) {
                // Time to print new statistics
                int64_t statistics_duration_µs = duration_cast<microseconds>(time_now - statistics_start_time).count();

                if (PERIODIC_STDIN_STATS == 1)
                    print_stdin_stats(stdin_wait_times_µs, statistics_duration_µs, cumulated_byte_count);

                last_statistics_print = time_now;
            }

            // These have been processed, and can now be removed:
            stdin_wait_times_µs.clear();
            cumulated_byte_count = 0;
            statistics_start_time = std::chrono::high_resolution_clock::now(); // Resetting statistics_start_time to now() for next round.
        }
    }

    // When leaving stdin_read_loop we want the application to close.
    int ret_code = shutdown(listening_socket_fd, SHUT_RDWR);
    if (ret_code != 0)
        cerr << "Failed attempt to shutdown the listening socket, return code = " << ret_code << "." << endl;

    delete[] stdin_read_buffer; // Now it's ok to return
    return;
}

bool create_listening_tcp_socket (uint16_t port_number, int& out_socket_fd)
{
    int listening_sock_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (listening_sock_fd == -1) {
        cerr << "Error during TCP socket creation." << endl;
        return false;
    }

    // TODO: See, test and understand about SO_REUSEPORT instead of SO_REUSEADDR
    const int enable = 1;
    int ret_code = setsockopt(listening_sock_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
    if (ret_code == -1) {
        cerr << "Error setting SO_REUSEADDR to listening socket." << endl;
        return false;
    }

    sockaddr_in6 srv_ip_port;
    memset(&srv_ip_port, 0, sizeof srv_ip_port);
    srv_ip_port.sin6_family = AF_INET6;
    srv_ip_port.sin6_addr = in6addr_any; // inet_pton(AF_INET6, "::1", &ip_port.sin6_addr);
    srv_ip_port.sin6_port = htons(port_number);

    // Translating resulting configuration back to text:
    char str_listen_addr[64] = { 0 };
    inet_ntop(AF_INET6, &srv_ip_port.sin6_addr, str_listen_addr, sizeof str_listen_addr);
    cerr << "Configuring TCP/IP socket to listen on [" << str_listen_addr << "]:" << ntohs(srv_ip_port.sin6_port) << "." << endl;

    ret_code = bind(listening_sock_fd, (sockaddr*)&srv_ip_port, sizeof srv_ip_port);
    if (ret_code != 0) {
        cerr << "Error during socket bind attempt. Return code = " << ret_code << "." << endl;
        cerr << "Ensure the port isn't already in use, and ensure sufficient privilege is granted to the application." << endl;
        close(listening_sock_fd);
        return false;
    }

    ret_code = listen(listening_sock_fd, 10); // setting max queue to 10 isn't a problem here, because clients will be almost immediately retrieved
    if (ret_code != 0) {
        cerr << "Error during socket listen attempt return code = " << ret_code << "." << endl;
        close(listening_sock_fd);
        return false;
    }

    // When this point is reached, we are good to go
    out_socket_fd = listening_sock_fd;
    return true;
}

int parse_arguments(int argc, char *argv[], uint16_t &port_number, vector<uint8_t> &expected_authorization_string)
{
    for (int i=0; i<argc; i++)
        cerr << "Received arg[" << i << "] = " << argv[i] << endl;

    // First argument always seems to be the name which has been used to call the app.
    // If we don't have at least 2 arguments, let's take a shortcut
    if (argc < 2)
        return 0;

    // else: let's see what the arguments are

    char *port_argument = nullptr;
    char *auth_argument = nullptr;

    for (int i=1; i<argc; i++) {
        // Extended parameters format handling:
        if (compare_starts(argv[i], port_parameter_extended))
            port_argument = argv[i] + strlen(port_parameter_extended);

        else if (compare_starts(argv[i], auth_parameter_extended))
            auth_argument = argv[i] + strlen(auth_parameter_extended);

        else if (compare_strings(argv[i], port_parameter_small) == true) {
            // Let's get the following argument
            if ((i + 1) >= argc) {
                cerr << "The " << port_parameter_small << " parameter isn't followed by any argument, exiting to avoid mistakes." << endl;
                return -1;
            }
            else {
                port_argument = argv[i+1];
                i++;
            }
        }

        else if (compare_strings(argv[i], auth_parameter_small) == true) {
            // Let's get the following argument
            if ((i + 1) >= argc) {
                cerr << "The " << auth_parameter_small << " parameter isn't followed by any argument, exiting to avoid mistakes." << endl;
                return -1;
            }
            else {
                auth_argument = argv[i+1];
                i++;
            }
        }
        else {
            cerr << "Unrecognized argument " << argv[i] << ", exiting to avoid mistakes." << endl;
            return -1;
        }
    }

    if (port_argument != nullptr) {
        int provided_port_number = atoi(port_argument); // Attempting to read as "int"

        if ((provided_port_number < 1) || (provided_port_number > 65535)) {
            cerr << "Incorrect provided port number (should be 1 to 65535), exiting to avoid mistakes." << endl;
            return -1;
        }
        else port_number = provided_port_number; // Here, we ensured the provided_port_number fits uint16_t
    }

    if (auth_argument != nullptr)
        cstr_to_vector(auth_argument, expected_authorization_string);

    return 0;
}

int main(int argc, char *argv[])
{
    cerr << "Pipe-Streamer - Stream stdin to connected HTTP clients, with zero latency"        << endl;
    cerr << "Copyright (C) 2026 - Julien ROBIN"                                                << endl;
    cerr << "--------------------------------------------------------------------------------" << endl;
    cerr << "This tool is open-source and free to use, licensed under GNU GPLv3 license."      << endl;
    cerr << "This program comes with ABSOLUTELY NO WARRANTY."                                  << endl;
    cerr << "This is free software, and you are welcome to redistribute it"                    << endl;
    cerr << "under certain conditions; see GNU GPLv3 full license description for details."    << endl;
    cerr << "--------------------------------------------------------------------------------" << endl;
    cerr << "Release 1.0.0 - 2026/11/26"                                                       << endl;
    cerr << "--------------------------------------------------------------------------------" << endl;
    cerr << "Usage:"                                                                           << endl;
    cerr << "pipe-streamer [options]"                                                          << endl;
    cerr                                                                                       << endl;
    cerr << "Available options:"                                                               << endl;
    cerr << "  -p PORT_NUMBER (TCP/IP listen port number for incoming HTTP connections)"       << endl;
    cerr << "  --port=PORT_NUMBER"                                                             << endl;
    cerr                                                                                       << endl;
    cerr << "  -a BASE_64_BASIC_HTTP_AUTH_STRING"                                              << endl;
    cerr << "  --auth=BASE_64_BASIC_HTTP_AUTH_STRING"                                          << endl;
    cerr                                                                                       << endl;
    cerr << "To create an optional base64_basic_http_auth_string, you can use the following:"  << endl;
    cerr << "  echo -n \"USERNAME:PASSWORD\" | base64"                                         << endl;
    cerr << "--------------------------------------------------------------------------------" << endl;
    cerr << "Valid listen ports numbers are 1 to 65535."                                       << endl;
    cerr << "Beware, ports numbers from 1 to 1023 generally need elevated privileges."         << endl;
    cerr << "Port range 32768-65535 may randomly be already used for outgoing connections:"    << endl;
    cerr << "Check your ip_local_port_range in case you are in doubt about those."             << endl;
    cerr                                                                                       << endl;
    cerr << "Warning: HTTP basic authentication isn't secure on public/unencrypted networks."  << endl;
    cerr << "This tool does no encryption on its own."                                         << endl;
    cerr << "--------------------------------------------------------------------------------" << endl;

    // Initializing default values
    uint16_t port_number = DEFAULT_PORT_NUMBER;
    vector<uint8_t> expected_authorization_string; // Empty by default

    int parsing_retvalue = parse_arguments(argc, argv, port_number, expected_authorization_string);

    if (parsing_retvalue < 0) // In case something went wrong when reading parameters:
        return parsing_retvalue; // Exiting the application to avoid ignoring configuration mistakes

    int listening_socket_fd = 0;
    bool ret = create_listening_tcp_socket(port_number, listening_socket_fd);
    if (ret == false)
        return -1; // In case of errors into create_listening_tcp_socket(), a message is already given to cerr.

    cerr << "Ready to transmit." << endl;
    cerr << "--------------------------------------------------------------------------------" << endl;

    // Following thread will read stdin using a loop, and transmit received bytes to connected clients.
    thread stdin_thread(stdin_relay_loop, listening_socket_fd); // Note, on stdin channel closure, listening_socket will be closed to unlock main loop below.

    thread_list_struct recv_thread_list; // Will keep a copy of client_reading_loop() dynamically started threads pointers, to ensure termination and deletion on exit.
    thread cleaner_thread(cleaning_loop, &recv_thread_list); // This one deletes finished threads pointers while the application isn't exiting

    while (true)
    {
        sockaddr_in6 client_ip_port;
        socklen_t client_ip_port_len = sizeof client_ip_port;

        // This call is unlocked by new client arrival, or by shutting down the listening socket from another thread:
        int accept_ret_value = accept(listening_socket_fd, (sockaddr*)&client_ip_port, &client_ip_port_len);

        // Is this a new client, or a listening socket shutdown?
        if (accept_ret_value <= 0) {
            cerr << "Listening socket has been closed (new client waiting function returned " << accept_ret_value << ")." << endl;
            cerr << "Exiting." << endl;
            break;
        }

        // Reaching this point means accept_ret_value is a new client file descriptor.
        int new_client = accept_ret_value; // This will be easier to read.

        clients_fd_lists_mutex.lock();
        int connected_clients_count = clients_fd_list.size();
        clients_fd_lists_mutex.unlock();

        if (connected_clients_count >= MAX_CLIENT_COUNT) {
            cerr << "Too many already connected clients (" << connected_clients_count << "), disconnecting incoming new client." << endl;
            close(new_client);
            continue; // Go back to the top of the loop.
        }

        clients_fd_lists_mutex.lock();
        clients_fd_list.push_back(new_client);
        clients_fd_lists_mutex.unlock();


        // These variables will be used to allow resource deletion on thread termination, and ensuring all threads are terminated before the application closes.
        std::promise<void> finish_signal;
        thread_and_state *new_thread_and_state = new thread_and_state;
        new_thread_and_state->future_finished_signal = new std::future<void>(finish_signal.get_future());
        new_thread_and_state->thread_ptr = new thread(client_reading_loop, new_client, expected_authorization_string, std::move(finish_signal), &recv_thread_list); // This starts the thread

        recv_thread_list.list_mutex.lock();
        recv_thread_list.thread_list.push_back(new_thread_and_state);
        recv_thread_list.list_mutex.unlock();
    }

    // The application is now about to exit

    // Closing the cleaner_thread (remaining resources will be released few lines below)
    recv_thread_list.list_mutex.lock();
    recv_thread_list.application_exiting = true;
    recv_thread_list.cleaning_thread_wake_up.notify_all(); // Waking up the cleaner_thread to ensure it checks the application_exiting variable...
    recv_thread_list.list_mutex.unlock();
    cleaner_thread.join(); // Waiting fot it to be terminated.

    int ret_code = close(listening_socket_fd);
    if (ret_code != 0)
        cerr << "Failed attempt to close the listening socket, return code = " << ret_code << endl;

    // Closing every client connection (this makes each client reading thread to terminate)
    clients_fd_lists_mutex.lock();
    for (int client_fd : clients_fd_list) shutdown(client_fd, SHUT_RDWR);
    granted_clients_fd_list.clear(); // This avoids new data transmission attempt to disconnecting sockets
    clients_fd_lists_mutex.unlock();

    // Wait for threads to terminate
    while (recv_thread_list.thread_list.size() > 0) {
        // We don't need to lock the "recv_thread_list.list_mutex" here, as both main while loop and cleaner_thread are over.
        thread_and_state *current_element = recv_thread_list.thread_list.front(); // Retrieve from the list
        recv_thread_list.thread_list.pop_front(); // Then remove from the list

        current_element->thread_ptr->join(); // Wait for this thread to terminate

        // Deleting associated resources
        delete current_element->thread_ptr;
        delete current_element->future_finished_signal;
        delete current_element;
    }

    // TODO: try to close the listening socket from outside the app
    stdin_thread.join(); // TODO: And ensure stdin_relay_loop terminates anyway

    cerr << "Clean exit finished, returning 0" << endl;
    return 0; // Clean exit, everything is supposed to be released
}
