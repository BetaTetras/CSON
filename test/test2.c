#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../cson.h"

int main(void){

    char src[] = "{\"a\" : { \"a1\" : true }}";

    JsonValue json = initCson(src);
    if(json.type != JSON_OBJECT){
        printf("Erreur connard\n");
        return 1;
    }
    size_t index_a = getIndexFromObject(json.value.object,"a");
    if(index_a == -1){
        printf("Erreur connard\n");
        return 1;
    }
    JsonValue* a = &json.value.object->listeOfPair[index_a].value;

    size_t index_a1 = getIndexFromObject(a->value.object,"a1");
    if(index_a1 == -1){
        printf("Erreur connard\n");
        return 1;
    }

    int value_A1 = a->value.object->listeOfPair[index_a1].value.value.integer;


    printf("Res = %d\n",json.value.object->listeOfPair[getIndexFromObject(json.value.object,"a")].value.value.object->listeOfPair[getIndexFromObject(json.value.object->listeOfPair[getIndexFromObject(json.value.object,"a")].value.value.object,"a1")].value.value.integer);
    printf("Res = %d\n",value_A1);

    return 0;
}