// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * mpi_exchange.c - two MPI ranks exchange messages both ways, then finalize: the program of run-linkfail.sh.
 *
 *   mpi_exchange [rounds] [size]
 *
 * Each round, rank 0 sends <size> bytes (default 1 MiB) to rank 1 and rank 1 sends them back; the data is checked.
 * Default 50 rounds. Rank 0 prints "mpi_exchange: done" after MPI_Finalize. Under a link failure the stack is meant to
 * end the job with an error (MPI_ERRORS_ARE_FATAL), never to wait for ever.
 */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
	int rank, size, rounds, len;
	char *buf;

	MPI_Init(&argc, &argv);
	MPI_Comm_rank(MPI_COMM_WORLD, &rank);
	MPI_Comm_size(MPI_COMM_WORLD, &size);
	rounds = argc > 1 ? atoi(argv[1]) : 50;
	len = argc > 2 ? atoi(argv[2]) : 1 << 20;
	if (size != 2 || rounds < 1 || len < 1) {
		if (!rank)
			fprintf(stderr, "mpi_exchange: two ranks, rounds and size above 0\n");
		MPI_Abort(MPI_COMM_WORLD, 2);
	}
	buf = malloc((size_t)len);
	if (!buf)
		MPI_Abort(MPI_COMM_WORLD, 2);
	for (int r = 0; r < rounds; r++) {
		char c = (char)('a' + r % 26);

		if (rank == 0) {
			memset(buf, c, (size_t)len);
			MPI_Send(buf, len, MPI_CHAR, 1, r, MPI_COMM_WORLD);
			MPI_Recv(buf, len, MPI_CHAR, 1, r, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
		} else {
			MPI_Recv(buf, len, MPI_CHAR, 0, r, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
			MPI_Send(buf, len, MPI_CHAR, 0, r, MPI_COMM_WORLD);
		}
		if (buf[0] != c || buf[len - 1] != c) {
			fprintf(stderr, "mpi_exchange: rank %d: wrong data in round %d\n", rank, r);
			MPI_Abort(MPI_COMM_WORLD, 3);
		}
	}
	free(buf);
	MPI_Finalize();
	if (!rank)
		printf("mpi_exchange: done\n");
	return 0;
}
