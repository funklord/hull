/*
 * fuzznet_face.c -- fuzznet's node with nothing of hull's in it, as
 * another program of the user's has it: test/fuzznet_test.py starts it
 * first, so that hull-fuzznet follows it and is asked through it.
 */

#include "node/daemon.h"

int main(int argc, char **argv)
{
	return fzn_daemon_main(argc, argv, NULL);
}
