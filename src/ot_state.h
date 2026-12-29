/* This software was written by Dirk Engling <erdgeist@erdgeist.org>
   It is considered beerware. Prost. Skol. Cheers or whatever. */

#ifndef OT_STATE_H__
#define OT_STATE_H__

/* Everything a tracker knows, handed from one process to the next, so that
   clients do not notice when a new version takes over: torrents, peers, what
   was counted, and the key that connection ids are made with.

   NULL unless the config names a file. It holds the addresses of all peers, is
   for the tracker's own eyes, and is removed once it has been read. */
extern const char *g_state_file;

/* Both are for when nobody is served, before the workers start and after they
   have stopped. A file that is damaged or from another kind of machine is left
   alone, and the tracker starts empty. */
void state_load(void);
void state_save(void);

/* Whether what is known now is going to be saved, as far as one can tell */
int  state_is_kept(void);

#endif
