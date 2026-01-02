// /c-server/server.c (COMPLETE AND UPDATED)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/stat.h>

// --- Constants and Environment Variables ---
#define SERVER_USER "c_user"
#define UPDATE_INTERVAL 30 // seconds
#define LOG_PREFIX "[c_user Server]"

// Global buffers for DB connection string parts
char DB_HOST[50];
char DB_USER[50];
char DB_PASS[50];
char DB_NAME[50];
int SERVER_PORT;

// --- Utility Functions ---

void get_env_vars() {
    // Get environment variables
    strncpy(DB_HOST, getenv("DB_HOST") ? getenv("DB_HOST") : "database", sizeof(DB_HOST) - 1);
    strncpy(DB_USER, getenv("DB_USER") ? getenv("DB_USER") : "root", sizeof(DB_USER) - 1);
    strncpy(DB_PASS, getenv("DB_PASS") ? getenv("DB_PASS") : "root@12345", sizeof(DB_PASS) - 1);
    strncpy(DB_NAME, getenv("DB_NAME") ? getenv("DB_NAME") : "project_db", sizeof(DB_NAME) - 1);
    
    // Ensure the strings are null-terminated
    DB_HOST[sizeof(DB_HOST) - 1] = '\0';
    DB_USER[sizeof(DB_USER) - 1] = '\0';
    DB_PASS[sizeof(DB_PASS) - 1] = '\0';
    DB_NAME[sizeof(DB_NAME) - 1] = '\0';

    SERVER_PORT = getenv("SERVER_PORT") ? atoi(getenv("SERVER_PORT")) : 5000;
}

// Function to run a SQL command using the external MySQL client
int execute_sql(const char *sql_query) {
    char command[1024];
    
    // Use the safer --password=... syntax for command execution.
    // Output redirected to /dev/null to keep Docker logs clean
    snprintf(command, sizeof(command),
             "mysql -h%s -u%s --password=%s -D%s -e \"%s\" > /dev/null 2>&1",
             DB_HOST, DB_USER, DB_PASS, DB_NAME, sql_query);
    
    // 0 means success
    return system(command); 
}

// Function to run a query and retrieve points and timestamp
int fetch_user_data(int *points, char *timestamp_str, size_t timestamp_size) {
    char command[1024];
    char temp_output[256]; // Need this buffer for fgets
    char *token;
    
    
    // SQL to retrieve points and timestamp
    const char *select_sql = "SELECT CONCAT_WS('|', points, DATE_FORMAT(datetime_stamp, '%%Y-%%m-%%d %%H:%%i:%%s')) FROM users WHERE user = '" SERVER_USER "' LIMIT 1;";    
    // Execute the query and save output to a temporary file
    snprintf(command, sizeof(command),
             "mysql -N -h%s -u%s --password=%s -D%s -e \"%s\" > /tmp/c_server_data.txt 2>/dev/null",
             DB_HOST, DB_USER, DB_PASS, DB_NAME, select_sql);
    
    if (system(command) != 0) { return -1; }
    
    FILE *fp = fopen("/tmp/c_server_data.txt", "r");
    if (fp == NULL) { return -1; }

    // Read the entire line from the file
    if (fgets(temp_output, sizeof(temp_output), fp) != NULL) {
        fclose(fp);

        // 1. Tokenize the string using the TAB character ('\t')
        token = strtok(temp_output, "|");
        if (token == NULL) return -1; 
        
        // Convert the first token (Points) to an integer
        *points = atoi(token);

        // 2. Get the second token (Timestamp)
        token = strtok(NULL, "\n"); // Use newline ('\n') as the delimiter for the rest of the string

        if (token == NULL) return -1; 
        
        // Copy the token (Timestamp) into the destination string
        strncpy(timestamp_str, token, timestamp_size - 1);
        timestamp_str[timestamp_size - 1] = '\0';
        
        // Strip potential trailing whitespace/newline that strtok might miss
        int len = strlen(timestamp_str);
        while (len > 0 && (timestamp_str[len - 1] == ' ' || timestamp_str[len - 1] == '\t' || timestamp_str[len - 1] == '\n' || timestamp_str[len - 1] == '\r')) {
            timestamp_str[--len] = '\0';
        }

        return 0; // Success
    }
    
    fclose(fp);
    return -1; // Failure
}


// --- Background Task: 30-Second Update Thread ---

void *database_update_task(void *arg) {
    printf("%s Background update task started...\n", LOG_PREFIX);
    
    // Give MySQL a few seconds to fully open its socket
    sleep(10); 
    
    // SQL to increment points and update timestamp for c_user
    const char *update_sql = "UPDATE users SET points = points + 1, datetime_stamp = NOW() WHERE user = '" SERVER_USER "';";
    const char *connect_sql = "SELECT 1;";
    
    int MAX_RETRIES = 10;
    int RETRY_DELAY = 3; 
    
    // Initial connection retry loop
    for (int attempt = 0; attempt < MAX_RETRIES; attempt++) {
        if (execute_sql(connect_sql) == 0) {
            printf("%s Database connection established successfully.\n", LOG_PREFIX);
            goto successful_connection;
        } else {
            printf("%s DB connection failed (Attempt %d/%d). Retrying in %d seconds...\n", LOG_PREFIX, attempt + 1, MAX_RETRIES, RETRY_DELAY);
            sleep(RETRY_DELAY);
        }
    }
    fprintf(stderr, "%s CRITICAL: Failed to connect to database. Update thread exiting.\n", LOG_PREFIX);
    return NULL; // Thread exit on failure
    
successful_connection: ;

    // Main 30-second update loop
    while (1) {
        if (execute_sql(update_sql) == 0) {
            printf("%s DB updated: Points incremented.\n", LOG_PREFIX);
        } else {
            fprintf(stderr, "%s ERROR: Failed to execute DB update command.\n", LOG_PREFIX);
        }
        sleep(UPDATE_INTERVAL); // Wait 30 seconds
    }
    return NULL;
}


// --- Main Socket Server Logic ---

int main(int argc, char *argv[]) {
    int server_fd, new_socket;
    struct sockaddr_in address;
    int opt = 1;
    int addrlen = sizeof(address);
    char buffer[1024] = {0};
    pthread_t update_thread;
    
    // CRITICAL: Disable buffering for immediate output
    setbuf(stdout, NULL); 
    
    get_env_vars();
    
    printf("%s Starting C Server on port %d...\n", LOG_PREFIX, SERVER_PORT);
    
    // 1. Start the background update thread (30-second loop)
    if (pthread_create(&update_thread, NULL, database_update_task, NULL) != 0) {
        perror("pthread_create failed");
        exit(EXIT_FAILURE);
    }

    // 2. Standard socket setup, bind, and listen
    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) == 0) { /* ... error check ... */ exit(EXIT_FAILURE); }
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &opt, sizeof(opt))) { /* ... error check ... */ exit(EXIT_FAILURE); }
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY; 
    address.sin_port = htons(SERVER_PORT);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) { /* ... error check ... */ exit(EXIT_FAILURE); }
    if (listen(server_fd, 3) < 0) { /* ... error check ... */ exit(EXIT_FAILURE); }
    
    printf("%s Listening for clients on 0.0.0.0:%d...\n", LOG_PREFIX, SERVER_PORT);

    // 3. Main Accept Loop
    while(1) {
        if ((new_socket = accept(server_fd, (struct sockaddr *)&address, (socklen_t*)&addrlen)) < 0) {
            perror("accept failed");
            continue; 
        }
        
        char client_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &address.sin_addr, client_ip, INET_ADDRSTRLEN);
        printf("%s Connection established from %s:%d\n", LOG_PREFIX, client_ip, ntohs(address.sin_port));

        // 3a. Read client request
        long valread = read(new_socket, buffer, 1024);
        printf("%s Received: %s", LOG_PREFIX, buffer);

        // 3b. Access database (Fetch current data)
        int current_points = 0;
        char timestamp_str[30] = "N/A";
        
        if (fetch_user_data(&current_points, timestamp_str, sizeof(timestamp_str)) == 0) {
            // Log successful database connection during client handling
            printf("%s Database connection established successfully.\n", LOG_PREFIX); 
        } else {
            printf("%s ERROR: Database fetch failed during client connection.\n", LOG_PREFIX);
        }

        // 3c. Send response in the required format
        char response_msg[256];
        snprintf(response_msg, sizeof(response_msg), 
                 "User: %s, Points: %d, Last Update: %s\n", 
                 SERVER_USER, current_points, timestamp_str);

        send(new_socket, response_msg, strlen(response_msg), 0);
        printf("%s Sent: %s", LOG_PREFIX, response_msg);
        
        // 3d. Close the connection
        close(new_socket);
        memset(buffer, 0, 1024);
    }
    
    close(server_fd);
    return 0;
}