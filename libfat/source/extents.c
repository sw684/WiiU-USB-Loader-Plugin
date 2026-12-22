/*
 extents.c (WUA Loader)
 Where an open file lies on the disc, as runs of contiguous sectors. With it, a caller can read any position of a
 big file straight from the disc: libfat's own seek follows the FAT cluster chain from the start of the file (or
 from the current position), which for a 4 GiB WUA chunk is up to ~130,000 FAT lookups per random seek (~40 ms per
 small file on the console).
*/
#include <fat.h>

#include "fatfile.h"
#include "file_allocation_table.h"
#include "lock.h"
#include "partition.h"

int fatFileExtents(void *fileStruct, FAT_EXTENT *out, int maxExtents, uint32_t *bytesPerSector, const DISC_INTERFACE **disc) {
	FILE_STRUCT *file = (FILE_STRUCT *) fileStruct;
	if (!file || !file->inUse || !file->partition) return -1;
	PARTITION *partition = file->partition;
	_FAT_lock(&partition->lock);
	uint64_t clusters = ((uint64_t) file->filesize + partition->bytesPerCluster - 1) / partition->bytesPerCluster;
	uint32_t cluster = file->startCluster;
	int count = 0;
	uint64_t done = 0;
	while (done < clusters) {
		if (!_FAT_fat_isValidCluster(partition, cluster) || count == maxExtents) { count = -1; break; }
		uint32_t first = cluster, run = 1;
		while (done + run < clusters) {
			uint32_t next = _FAT_fat_nextCluster(partition, cluster);
			if (next != cluster + 1) { cluster = next; break; }
			cluster = next;
			run++;
		}
		out[count].fileOffset = done * partition->bytesPerCluster;
		out[count].sector     = _FAT_fat_clusterToSector(partition, first);
		out[count].sectors    = (uint64_t) run * partition->sectorsPerCluster;
		count++;
		done += run;
	}
	if (bytesPerSector) *bytesPerSector = partition->bytesPerSector;
	if (disc) *disc = partition->disc;
	_FAT_unlock(&partition->lock);
	return count;
}

int fatFileSetPosition(void *fileStruct, uint32_t position, const FAT_EXTENT *ext, int count) {
	FILE_STRUCT *file = (FILE_STRUCT *) fileStruct;
	if (!file || !file->inUse || !file->partition || count <= 0 || position >= file->filesize) return -1;
	PARTITION *partition = file->partition;
	// run holding position (runs are in file order)
	int lo = 0, hi = count - 1;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if (ext[mid].fileOffset <= position) lo = mid;
		else hi = mid - 1;
	}
	uint64_t in = position - ext[lo].fileOffset;
	if (in >= ext[lo].sectors * partition->bytesPerSector || ext[lo].sector < partition->dataStart) return -1;
	_FAT_lock(&partition->lock);
	uint32_t firstCluster = (uint32_t) ((ext[lo].sector - partition->dataStart) / partition->sectorsPerCluster) + CLUSTER_FIRST;
	file->rwPosition.cluster = firstCluster + (uint32_t) (in / partition->bytesPerCluster);
	file->rwPosition.sector  = (position % partition->bytesPerCluster) / partition->bytesPerSector;
	file->rwPosition.byte    = position % partition->bytesPerSector;
	file->currentPosition    = position;
	_FAT_unlock(&partition->lock);
	return 0;
}
