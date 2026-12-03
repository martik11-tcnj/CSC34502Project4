all:
	gcc -o main_server main_server.c -pthread
	gcc -o main_client main_client.c -lssh