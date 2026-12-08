/*****************************************************************************/
/*IMPORTANT:  READ BEFORE DOWNLOADING, COPYING, INSTALLING OR USING.         */
/*By downloading, copying, installing or using the software you agree        */
/*to this license.  If you do not agree to this license, do not download,    */
/*install, copy or use the software.                                         */
/*                                                                           */
/*                                                                           */
/*Copyright (c) 2005 Northwestern University                                 */
/*All rights reserved.                                                       */

/*Redistribution of the software in source and binary forms,                 */
/*with or without modification, is permitted provided that the               */
/*following conditions are met:                                              */
/*                                                                           */
/*1       Redistributions of source code must retain the above copyright     */
/*        notice, this list of conditions and the following disclaimer.      */
/*                                                                           */
/*2       Redistributions in binary form must reproduce the above copyright   */
/*        notice, this list of conditions and the following disclaimer in the */
/*        documentation and/or other materials provided with the distribution.*/ 
/*                                                                            */
/*3       Neither the name of Northwestern University nor the names of its    */
/*        contributors may be used to endorse or promote products derived     */
/*        from this software without specific prior written permission.       */
/*                                                                            */
/*THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS    */
/*IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED      */
/*TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY, NON-INFRINGEMENT AND         */
/*FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL          */
/*NORTHWESTERN UNIVERSITY OR ITS CONTRIBUTORS BE LIABLE FOR ANY DIRECT,       */
/*INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES          */
/*(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR          */
/*SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)          */
/*HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,         */
/*STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN    */
/*ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE             */
/*POSSIBILITY OF SUCH DAMAGE.                                                 */
/******************************************************************************/
/*************************************************************************/
/**   File:         kmeans_clustering.c                                 **/
/**   Description:  Regular k-means clustering with VELOC+ReOMP CR      **/
/**                                                                     **/
/**   CR integration: checkpoint/restart via cr_driver                  **/
/*************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <float.h>
#include <math.h>
#include "kmeans.h"
#include "cr_driver.h"
#include <omp.h>

#define RANDOM_MAX 2147483647

#ifndef FLT_MAX
#define FLT_MAX 3.40282347e+38
#endif

// ---- CR configuration global (set by kmeans.c) -----------------------
#ifndef CKPT_INTERVAL
#define CKPT_INTERVAL 10
#endif

extern int cr_ckpt_interval;

// ---- Static globals for VELOC persistence across restarts ------------
// These must survive VELOC_Recover_mem which restores heap memory.
// They are part of the cr_app_state_t struct passed at checkpoint time.
static int   g_kmeans_loop  = 0;
/* TSAN verification: intentional data race to confirm TSAN is working */
static int   g_tsan_race_test = 0;
static float g_kmeans_delta = 0.0f;

// ---- Externally visible flag (set by kmeans.c) -----------------------
// (no extern needed; we use cr_ckpt_interval from kmeans.c)

float euclid_dist_2(float *pt1, float *pt2, int numdims) {
    int i;
    float ans = 0.0;
    for (i=0; i<numdims; i++)
        ans += (pt1[i]-pt2[i]) * (pt1[i]-pt2[i]);
    return ans;
}

int find_nearest_point(float *pt, int nfeatures, float **pts, int npts) {
    int index = 0, i;
    float max_dist = FLT_MAX;
    for (i=0; i<npts; i++) {
        float dist = euclid_dist_2(pt, pts[i], nfeatures);
        if (dist < max_dist) {
            max_dist = dist;
            index    = i;
        }
    }
    return index;
}

float **kmeans_clustering(float **feature,    /* in: [npoints][nfeatures] */
                          int     nfeatures,
                          int     npoints,
                          int     nclusters,
                          float   threshold,
                          int    *membership) /* out: [npoints] */
{
    int      i, j, k, nthreads, index, loop;
    float    delta;
    float  **clusters;       /* out: [nclusters][nfeatures] */
    int     *new_centers_len; /* [nclusters]: no. of points in each cluster */
    float  **new_centers;     /* [nclusters][nfeatures] */
    int     num_omp_threads;
    int    **partial_new_centers_len;  /* [nthreads][nclusters] */
    float ***partial_new_centers;      /* [nthreads][nclusters][nfeatures] */

    nthreads = omp_get_max_threads();
    num_omp_threads = nthreads;

    /* allocate and initialize cluster centers */
    clusters    = (float**) malloc(nclusters *             sizeof(float*));
    clusters[0] = (float*)  malloc(nclusters * nfeatures * sizeof(float));
    for (i=1; i<nclusters; i++)
        clusters[i] = clusters[i-1] + nfeatures;

    /* randomly pick cluster centers */
    for (i=0; i<nclusters; i++) {
        int n = (int)rand() % npoints;
        for (j=0; j<nfeatures; j++)
            clusters[i][j] = feature[n][j];
    }

    for (i=0; i<npoints; i++)
        membership[i] = -1;
    /* Register working arrays with VELOC for in-place recovery */
    cr_drv_protect(clusters[0], membership, nclusters, nfeatures, npoints);

    /* ---- CR: restore from checkpoint ---- */
    loop  = 0;
    delta = 0.0;
    g_kmeans_loop  = 0;
    g_kmeans_delta = 0.0;

    {
        int ckpt_version = cr_drv_restart_test();
        if (ckpt_version >= 0) {
            printf("[KMEANS] Restoring from checkpoint version %d ...\n", ckpt_version);
            cr_app_state_t restored_state;
            memset(&restored_state, 0, sizeof(restored_state));
            restored_state.clusters_data = clusters[0];
            restored_state.membership    = membership;

            if (cr_drv_restore(ckpt_version, &restored_state) == 0) {
                /* Validate dimensions match */
                if (restored_state.nclusters == nclusters &&
                    restored_state.nfeatures == nfeatures &&
                    restored_state.npoints   == npoints) {

                    loop  = restored_state.loop + 1;
                    delta = restored_state.delta;
                    g_kmeans_loop  = loop;
                    g_kmeans_delta = delta;

                    printf("[KMEANS] Restored: loop=%d delta=%.6f ncl=%d npts=%d\n",
                           loop, delta, nclusters, npoints);
                } else {
                    fprintf(stderr, "[KMEANS] Dimension mismatch: ckpt(ncl=%d,nfeat=%d,npts=%d) "
                            "vs app(ncl=%d,nfeat=%d,npts=%d)\n",
                            restored_state.nclusters, restored_state.nfeatures,
                            restored_state.npoints,
                            nclusters, nfeatures, npoints);
                }
            } else {
                fprintf(stderr, "[KMEANS] Restore failed, starting fresh\n");
                loop  = 0;
                delta = 0.0;
            }
        }
    }

    /* allocate temporary arrays */
    new_centers_len = (int*) calloc(nclusters, sizeof(int));
    new_centers    = (float**) malloc(nclusters *            sizeof(float*));
    new_centers[0] = (float*)  calloc(nclusters * nfeatures, sizeof(float));
    for (i=1; i<nclusters; i++)
        new_centers[i] = new_centers[i-1] + nfeatures;

    partial_new_centers_len    = (int**) malloc(nthreads * sizeof(int*));
    partial_new_centers_len[0] = (int*)  calloc(nthreads*nclusters, sizeof(int));
    for (i=1; i<nthreads; i++)
        partial_new_centers_len[i] = partial_new_centers_len[i-1]+nclusters;

    partial_new_centers    = (float***)malloc(nthreads * sizeof(float**));
    partial_new_centers[0] = (float**) malloc(nthreads*nclusters * sizeof(float*));
    for (i=1; i<nthreads; i++)
        partial_new_centers[i] = partial_new_centers[i-1] + nclusters;

    for (i=0; i<nthreads; i++) {
        for (j=0; j<nclusters; j++)
            partial_new_centers[i][j] = (float*)calloc(nfeatures, sizeof(float));
    }
    printf("num of threads = %d\n", num_omp_threads);

    int start_loop = loop;
    do {
        delta = 0.0;
        omp_set_num_threads(num_omp_threads);
        #pragma omp parallel \
                shared(feature,clusters,membership,partial_new_centers,partial_new_centers_len)
        {
            int tid = omp_get_thread_num();
            g_tsan_race_test++;  /* intentional race for TSAN verification */
            #pragma omp for \
                        private(i,j,index) \
                        firstprivate(npoints,nclusters,nfeatures) \
                        schedule(static) \
                        reduction(+:delta)
            for (i=0; i<npoints; i++) {
                index = find_nearest_point(feature[i], nfeatures, clusters, nclusters);
                if (membership[i] != index) delta += 1.0;
                membership[i] = index;
                partial_new_centers_len[tid][index]++;
                for (j=0; j<nfeatures; j++)
                    partial_new_centers[tid][index][j] += feature[i][j];
            }
        }

        /* array reduction */
        for (i=0; i<nclusters; i++) {
            for (j=0; j<nthreads; j++) {
                new_centers_len[i] += partial_new_centers_len[j][i];
                partial_new_centers_len[j][i] = 0.0;
                for (k=0; k<nfeatures; k++) {
                    new_centers[i][k] += partial_new_centers[j][i][k];
                    partial_new_centers[j][i][k] = 0.0;
                }
            }
        }

        /* update cluster centers */
        for (i=0; i<nclusters; i++) {
            for (j=0; j<nfeatures; j++) {
                if (new_centers_len[i] > 0)
                    clusters[i][j] = new_centers[i][j] / new_centers_len[i];
                new_centers[i][j] = 0.0;
            }
            new_centers_len[i] = 0;
        }

        /* update static globals for VELOC persistence */
        g_kmeans_loop  = loop;
        g_kmeans_delta = delta;

        /* ---- CR: periodic checkpoint ---- */
        if (cr_ckpt_interval > 0 && loop > start_loop && (loop % cr_ckpt_interval) == 0) {
            cr_app_state_t ckpt_state;
            ckpt_state.clusters_data = clusters[0];
            ckpt_state.membership    = membership;
            ckpt_state.nclusters     = nclusters;
            ckpt_state.nfeatures     = nfeatures;
            ckpt_state.npoints       = npoints;
            ckpt_state.loop          = g_kmeans_loop;
            ckpt_state.delta         = g_kmeans_delta;

            cr_drv_checkpoint(loop, "periodic", &ckpt_state);
        }

        loop++;
    } while (delta > threshold && loop < 500);

    free(new_centers[0]);
    free(new_centers);
    free(new_centers_len);

    return clusters;
}
