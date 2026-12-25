// lazyverilog patch: spliced into slang's source/text/SourceManager.cpp ahead of
// getColumnNumber() by CMakeLists.txt.  Where the tokens stand that a `` joined
// into another one.  A joined token has the location of its first part, and
// nothing else says that the others were not used as they are.
void SourceManager::addPasted(SourceLocation location) {
    std::unique_lock lock(mutex);
    pasted.push_back(location);
}

std::vector<SourceLocation> SourceManager::getPasted() const {
    std::shared_lock lock(mutex);
    return pasted;
}

