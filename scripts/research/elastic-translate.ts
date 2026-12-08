import binaryen from 'binaryen';
import { loadBinaryen } from '../../src/derived/swap/walk.ts';

loadBinaryen(binaryen);

export * from '../../src/derived/swap/translate.ts';
