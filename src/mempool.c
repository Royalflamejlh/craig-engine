#include "mempool.h"
#include <stdlib.h>

static struct DynamicNodePool nodePool = {NULL, NULL, 0, 0, 0};

void initializeNodePool(void) {
    nodePool.size = INITIAL_POOL_SIZE;
    nodePool.usedCount = 0;
    nodePool.nextAvailable = 0;
    nodePool.nodes = (Node*)malloc(nodePool.size * sizeof(Node));
    nodePool.used = (i32*)malloc(nodePool.size * sizeof(i32));
    if(!nodePool.used || !nodePool.nodes) {
        perror("Failed to initialize node pool");
        nodePool.size = 0;
    }
    for (size_t i = 0; i < nodePool.size; i++) {
        nodePool.used[i] = 0;
    }
    
}

static void resizeNodePool(void) {
    size_t oldSize = nodePool.size;
    size_t newSize = oldSize * 2;
    Node* newNodes = (Node*)realloc(nodePool.nodes, newSize * sizeof(Node));
    if (newNodes) nodePool.nodes = newNodes;
    i32* newUsed = (i32*)realloc(nodePool.used, newSize * sizeof(i32));
    if (newUsed) nodePool.used = newUsed;
    if (!newNodes || !newUsed) {
        perror("Failed to resize node pool");
        return; // Keep the old size, allocateNode will return NULL_NODE
    }

    for (size_t i = oldSize; i < newSize; i++) {
        nodePool.used[i] = 0;
    }

    nodePool.size = newSize;
    nodePool.nextAvailable = oldSize; // First slot of the newly added region
}

size_t allocateNode(void) {
    if (nodePool.usedCount == nodePool.size) {
        resizeNodePool();
    }

    for (size_t i = nodePool.nextAvailable; i < nodePool.size; i++) {
        if (!nodePool.used[i]) {
            nodePool.used[i] = 1;
            nodePool.usedCount++;
            nodePool.nextAvailable = i + 1;
            return i;
        }
    }
    
    return NULL_NODE;
}

void freeNode(size_t index) {
    if (index < nodePool.size) {
        if (nodePool.used[index]) {
            nodePool.used[index] = 0;
            nodePool.usedCount--;
            if (index < nodePool.nextAvailable) {
                nodePool.nextAvailable = index;
            }
        }
    }
}

Node* getNode(size_t index) {
    if (index < nodePool.size && nodePool.used[index]) {
        return &nodePool.nodes[index];
    }
    return NULL; // Invalid index or node not in use
}
