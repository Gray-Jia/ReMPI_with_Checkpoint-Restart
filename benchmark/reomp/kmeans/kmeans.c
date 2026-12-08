/*****************************************************************************/
/* K-means clustering with VELOC + ReOMP CR support                          */
/*                                                                           */
/* Usage:                                                                    */
/*   kmeans_veloc_reomp <veloc_cfg> -i <file> -k <nclusters> -n <threads>   */
/*                      [-c <interval>] [--restore] [-v <version>]           */
/*****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <float.h>
#include <fcntl.h>
#include <unistd.h>
#include <omp.h>

#include "kmeans.h"
#include "getopt.h"
#include "cr_driver.h"

extern double omp_get_wtime(void);

int cr_ckpt_interval = 0;

static void usage(char *argv0) {
    const char *help =
        "Usage: %s <veloc_cfg> [options]\n"
        "  -i <file>      input data file\n"
        "  -k <int>       number of clusters (default: 5)\n"
        "  -n <int>       number of OpenMP threads\n"
        "  -c <int>       checkpoint interval in iterations (0=disable)\n"
        "  -r             restore from latest checkpoint on startup\n"
        "  -v <int>       restore from specific checkpoint version\n"
        "  -t <float>     threshold (default: 0.001)\n"
        "  -b             binary input file mode\n";
    printf(help, argv0);
    exit(1);
}

int main(int argc, char **argv) {
           int     opt;
           extern int   optind;
           int     num_omp_threads = 1;
           int     nclusters    = 5;
           char   *filename     = 0;
           char   *veloc_cfg    = 0;
           int     restore_flag = 0;
           int     restore_ver  = 0;
           float  *buf;
           float **attributes;
           float **cluster_centres = NULL;
           int     i, j;

           int     numAttributes;
           int     numObjects;
           char    line[1024];
           int     isBinaryFile = 0;
           int     nloops       = 1;
           float   threshold    = 0.001;
           double  timing;

    while ((opt = getopt(argc, argv, "i:k:t:b:c:n:v:r?")) != EOF) {
        switch (opt) {
            case 'i': filename    = optarg; break;
            case 'b': isBinaryFile = 1;     break;
            case 't': threshold   = (float)atof(optarg); break;
            case 'k': nclusters   = atoi(optarg);        break;
            case 'c': cr_ckpt_interval = atoi(optarg); break;
            case 'n': num_omp_threads = atoi(optarg);    break;
            case 'v': restore_ver = atoi(optarg); break;
            case 'r':  restore_flag = 1;       break;
            case '?': usage(argv[0]); break;
            default:  usage(argv[0]); break;
        }
    }

    if (filename == 0) usage(argv[0]);

    /* first positional argument = VELOC config file (like HPCCG) */
    if (veloc_cfg == 0 && optind < argc) {
        veloc_cfg = argv[optind];
    }

    /* setup OpenMP */
    omp_set_num_threads(num_omp_threads);

    /* ---- CR initialization ---- */
    printf("[KMEANS] CR mode: %s\n", CR_MODE_NAME);
    if (cr_drv_init(0, veloc_cfg) != 0) {
        fprintf(stderr, "[KMEANS] CR driver init failed\n");
    }

    /* ---- Check if we are restoring ---- */
    int is_restore_run = 0;
    if (restore_flag || restore_ver > 0) {
        is_restore_run = 1;
        if (restore_ver == 0) {
            int test_ver = cr_drv_restart_test();
            if (test_ver >= 0) {
                restore_ver = test_ver;
                printf("[KMEANS] Restart checkpoint found: version=%d\n", test_ver);
            } else {
                fprintf(stderr, "[KMEANS] Restore requested but no checkpoint found, starting fresh\n");
                is_restore_run = 0;
            }
        }
    }

    numAttributes = numObjects = 0;

    /* from the input file, get the numAttributes and numObjects ------------*/
    if (isBinaryFile) {
        int infile;
        if ((infile = open(filename, O_RDONLY, "0600")) == -1) {
            fprintf(stderr, "Error: no such file (%s)\n", filename);
            exit(1);
        }
        read(infile, &numObjects,    sizeof(int));
        read(infile, &numAttributes, sizeof(int));

        buf           = (float*) malloc(numObjects*numAttributes*sizeof(float));
        attributes    = (float**)malloc(numObjects*             sizeof(float*));
        attributes[0] = (float*) malloc(numObjects*numAttributes*sizeof(float));
        for (i=1; i<numObjects; i++)
            attributes[i] = attributes[i-1] + numAttributes;

        read(infile, buf, numObjects*numAttributes*sizeof(float));
        close(infile);
    }
    else {
        FILE *infile;
        if ((infile = fopen(filename, "r")) == NULL) {
            fprintf(stderr, "Error: no such file (%s)\n", filename);
            exit(1);
        }
        while (fgets(line, 1024, infile) != NULL)
            if (strtok(line, " \t\n") != 0)
                numObjects++;
        rewind(infile);
        while (fgets(line, 1024, infile) != NULL) {
            if (strtok(line, " \t\n") != 0) {
                while (strtok(NULL, " ,\t\n") != NULL) numAttributes++;
                break;
            }
        }

        buf           = (float*) malloc(numObjects*numAttributes*sizeof(float));
        attributes    = (float**)malloc(numObjects*             sizeof(float*));
        attributes[0] = (float*) malloc(numObjects*numAttributes*sizeof(float));
        for (i=1; i<numObjects; i++)
            attributes[i] = attributes[i-1] + numAttributes;
        rewind(infile);
        i = 0;
        while (fgets(line, 1024, infile) != NULL) {
            if (strtok(line, " \t\n") == NULL) continue;
            for (j=0; j<numAttributes; j++) {
                buf[i] = (float)atof(strtok(NULL, " ,\t\n"));
                i++;
            }
        }
        fclose(infile);
    }
    printf("I/O completed\n");

    memcpy(attributes[0], buf, numObjects*numAttributes*sizeof(float));

    timing = omp_get_wtime();
    for (i=0; i<nloops; i++) {
        cluster_centres = NULL;
        cluster(numObjects,
                numAttributes,
                attributes,
                nclusters,
                threshold,
                &cluster_centres
               );
    }
    timing = omp_get_wtime() - timing;

    for (i = 0; i < nclusters; ++i) {
        printf("BENCHMARK_CENTER %d", i);
        for (j = 0; j < numAttributes; ++j) {
            printf(" %.9g", cluster_centres[i][j]);
        }
        printf("\n");
    }

    printf("number of Clusters %d\n", nclusters);
    printf("number of Attributes %d\n\n", numAttributes);
    printf("Time for process: %f\n", timing);

    free(attributes);
    free(cluster_centres[0]);
    free(cluster_centres);
    free(buf);

    /* ---- CR finalize ---- */
    cr_drv_finalize();

    return 0;
}